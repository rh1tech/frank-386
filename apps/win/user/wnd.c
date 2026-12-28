/*
 * wnd.c - window classes, window tree, geometry, visibility, activation.
 *
 * Window and client rectangles are kept in screen coordinates; moving a
 * window moves its descendants. Siblings are ordered top to bottom. New
 * top-level windows go on top, new children at the bottom (so the first
 * control of a dialog is the first one GetWindow(GW_CHILD) returns, as in
 * Windows).
 *
 * Copyright (c) 2026 murm386 contributors. MIT License.
 */
#include <stdlib.h>
#include <string.h>
#include "user.h"

wuser U;

/* ---------------------------------------------------------------- classes */

static wclass *classes;

static int class_is(const wclass *c, LPCSTR name)
{
    return IS_INTRESOURCE(name) ? c->atom == (ATOM)(uintptr_t)name : !lstrcmpi(c->name, name);
}

/* Application classes belong to the instance that registered them (each
 * task has its own copy of the program); global classes serve everyone.
 * The calling task's own class wins. */
wclass *user_find_class(LPCSTR name)
{
    if (!name)
        return NULL;
    HTASK me = task_current()->h;
    wclass *global = NULL;
    for (wclass *c = classes; c; c = c->next) {
        if (!class_is(c, name))
            continue;
        if (c->wc.hInstance == me && !(c->wc.style & CS_GLOBALCLASS))
            return c;
        if (!global && ((c->wc.style & CS_GLOBALCLASS) || !c->wc.hInstance))
            global = c;
    }
    return global;
}

/* classes of a finished task */
void user_unregister_task_classes(HTASK task)
{
    for (wclass **pp = &classes; *pp;) {
        wclass *c = *pp;
        if (c->wc.hInstance == task && task) {
            *pp = c->next;
            DeleteAtom(c->atom);
            win_free(c->name);
            win_free(c->extra);
            win_free(c);
            continue;
        }
        pp = &c->next;
    }
}

ATOM WINAPI RegisterClass(const WNDCLASS *wc)
{
    char atom_name[64];
    if (!wc || !wc->lpszClassName)
        return 0;
    if (IS_INTRESOURCE(wc->lpszClassName)) {    /* an atom: its name's class */
        WNDCLASS named = *wc;
        if (!GetAtomName((ATOM)(uintptr_t)wc->lpszClassName, atom_name, sizeof(atom_name)))
            return 0;
        named.lpszClassName = atom_name;
        return RegisterClass(&named);
    }
    wclass *same = user_find_class(wc->lpszClassName);
    if (same && (same->wc.hInstance == wc->hInstance || (same->wc.style & CS_GLOBALCLASS)))
        return 0;
    wclass *c = (wclass *)win_alloc(sizeof(*c));
    if (!c)
        return 0;
    c->name = win_strdup(wc->lpszClassName);
    if (!c->name) {
        win_free(c);
        return 0;
    }
    c->atom = AddAtom(wc->lpszClassName);
    c->extra = wc->cbClsExtra > 0 ? (uint8_t *)win_alloc((size_t)wc->cbClsExtra) : NULL;
    if (!c->atom || (wc->cbClsExtra > 0 && !c->extra)) {
        if (c->atom)
            DeleteAtom(c->atom);
        win_free(c->name);
        win_free(c);
        return 0;
    }
    c->wc = *wc;
    c->wc.lpszClassName = c->name;
    c->next = classes;
    classes = c;
    return c->atom;
}

void user_register_builtin(LPCSTR name, WNDPROC proc, UINT style, int extra,
                           HCURSOR cur, HBRUSH bg)
{
    WNDCLASS wc;
    memset(&wc, 0, sizeof(wc));
    wc.style = style | CS_GLOBALCLASS;
    wc.lpfnWndProc = proc;
    wc.cbWndExtra = extra;
    wc.hCursor = cur;
    wc.hbrBackground = bg;
    wc.lpszClassName = name;
    RegisterClass(&wc);
}

/* An active window retains w->cls until WM_NCDESTROY finishes. */
static int class_has_window(wwnd *w, const wclass *c)
{
    for (; w; w = w->next) {
        if (w->cls == c || class_has_window(w->child, c))
            return 1;
    }
    return 0;
}

BOOL WINAPI UnregisterClass(LPCSTR name, HINSTANCE inst)
{
    if (!name)
        return FALSE;
    for (wclass **pp = &classes; *pp; pp = &(*pp)->next) {
        wclass *c = *pp;
        if (c->wc.hInstance == inst &&
            (IS_INTRESOURCE(name) ? c->atom == (ATOM)(uintptr_t)name : !lstrcmpi(c->name, name))) {
            if (class_has_window(U.desktop, c))
                return FALSE;
            *pp = c->next;
            DeleteAtom(c->atom);
            win_free(c->name);
            win_free(c->extra);
            win_free(c);
            return TRUE;
        }
    }
    return FALSE;
}

BOOL WINAPI GetClassInfo(HINSTANCE inst, LPCSTR name, LPWNDCLASS wc)
{
    (void)inst;
    wclass *c = user_find_class(name);
    if (!c)
        return FALSE;
    *wc = c->wc;
    return TRUE;
}

int WINAPI GetClassName(HWND h, LPSTR buf, int max)
{
    wwnd *w = user_wnd(h);
    if (!w || max <= 0)
        return 0;
    lstrcpyn(buf, w->cls->name, max);
    return lstrlen(buf);
}

/* the class's extra bytes at index, n of them: NULL if beyond */
static uint8_t *class_extra(wwnd *w, int index, int n)
{
    return w && index >= 0 && w->cls->extra && index + n <= w->cls->wc.cbClsExtra ?
           w->cls->extra + index : NULL;
}

/* a WORD of the class's: its extra bytes, or one of its fields */
static WORD *class_word(wwnd *w, int index)
{
    if (!w)
        return NULL;
    switch (index) {
    case GCW_HBRBACKGROUND: return &w->cls->wc.hbrBackground;
    case GCW_HCURSOR: return &w->cls->wc.hCursor;
    case GCW_HICON: return &w->cls->wc.hIcon;
    case GCW_HMODULE: return &w->cls->wc.hInstance;
    }
    return NULL;
}

LONG WINAPI GetClassLong(HWND h, int index)
{
    wwnd *w = user_wnd(h);
    uint8_t *p = class_extra(w, index, 4);
    if (p)
        return (LONG)(p[0] | p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24);
    if (w && index == GCL_WNDPROC)
        return (LONG)(intptr_t)w->cls->wc.lpfnWndProc;
    return 0;
}

LONG WINAPI SetClassLong(HWND h, int index, LONG v)
{
    wwnd *w = user_wnd(h);
    LONG old = GetClassLong(h, index);
    uint8_t *p = class_extra(w, index, 4);
    if (p) {
        p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8);
        p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
    } else if (w && index == GCL_WNDPROC) {     /* the class's windows made from now on */
        w->cls->wc.lpfnWndProc = (WNDPROC)(intptr_t)v;
    } else {
        return 0;
    }
    return old;
}

WORD WINAPI GetClassWord(HWND h, int index)
{
    wwnd *w = user_wnd(h);
    uint8_t *p = class_extra(w, index, 2);
    WORD *f = class_word(w, index);
    if (p)
        return (WORD)(p[0] | p[1] << 8);
    if (f)
        return *f;
    if (!w)
        return 0;
    switch (index) {
    case GCW_STYLE: return (WORD)w->cls->wc.style;
    case GCW_CBWNDEXTRA: return (WORD)w->cls->wc.cbWndExtra;
    case GCW_CBCLSEXTRA: return (WORD)w->cls->wc.cbClsExtra;
    case GCW_ATOM: return w->cls->atom;
    }
    return 0;
}

WORD WINAPI SetClassWord(HWND h, int index, WORD v)
{
    wwnd *w = user_wnd(h);
    WORD old = GetClassWord(h, index);
    uint8_t *p = class_extra(w, index, 2);
    WORD *f = class_word(w, index);
    if (p) {
        p[0] = (uint8_t)v;
        p[1] = (uint8_t)(v >> 8);
    } else if (f) {
        *f = v;
    } else if (w && index == GCW_STYLE) {
        w->cls->wc.style = v;
    } else {
        return 0;
    }
    return old;
}

/* ---------------------------------------------------------------- tree */

wwnd *user_wnd(HWND h)
{
    if (!h)
        return NULL;
    return (wwnd *)win_handle_get(h, WOBJ_WINDOW);
}

wwnd *user_toplevel(wwnd *w)
{
    while (w && w->parent && w->parent != U.desktop && (w->style & WS_CHILD))
        w = w->parent;
    return w;
}

static void unlink_wnd(wwnd *w)
{
    win_sys.vis_gen++;
    if (!w->parent)
        return;
    for (wwnd **pp = &w->parent->child; *pp; pp = &(*pp)->next)
        if (*pp == w) {
            *pp = w->next;
            break;
        }
    w->next = NULL;
}

/* Top-level windows' layers: the ones kept on top (WS_EX_TOPMOST), the
 * others, the shell's desktop window (SetShellWindow) under them all */
static int layer(const wwnd *w)
{
    return w->style & WS_CHILD ? 1 : w->exstyle & WS_EX_TOPMOST ? 2 : w->h != U.shell_wnd;
}

/* the first one of its layer (among a parent's children the first) */
static void link_top(wwnd *w)
{
    win_sys.vis_gen++;
    wwnd **pp = &w->parent->child;
    while (*pp && layer(*pp) > layer(w))
        pp = &(*pp)->next;
    w->next = *pp;
    *pp = w;
}

static int is_top(const wwnd *w)
{
    const wwnd *t = w->parent->child;
    while (t && t != w && layer(t) > layer(w))
        t = t->next;
    return t == w;
}

static void link_bottom(wwnd *w)
{
    win_sys.vis_gen++;
    wwnd **pp = &w->parent->child;
    while (*pp && layer(*pp) >= layer(w))
        pp = &(*pp)->next;
    w->next = *pp;
    *pp = w;
}

static void link_after(wwnd *w, wwnd *after)
{
    win_sys.vis_gen++;
    w->next = after->next;
    after->next = w;
}

int user_is_visible(const wwnd *w)
{
    for (; w; w = w->parent)
        if (!(w->style & WS_VISIBLE))
            return 0;
    return 1;
}

BOOL WINAPI IsWindow(HWND h) { wwnd *w = user_wnd(h); return w && !w->destroying; }

BOOL WINAPI IsChild(HWND hp, HWND h)
{
    wwnd *p = user_wnd(hp), *w = user_wnd(h);
    if (!p || !w)
        return FALSE;
    while ((w->style & WS_CHILD) && w->parent) {
        w = w->parent;
        if (w == p)
            return TRUE;
    }
    return FALSE;
}

BOOL WINAPI IsWindowVisible(HWND h) { wwnd *w = user_wnd(h); return w && user_is_visible(w); }
BOOL WINAPI IsWindowEnabled(HWND h) { wwnd *w = user_wnd(h); return w && !(w->style & WS_DISABLED); }
HTASK WINAPI GetWindowTask(HWND h) { wwnd *w = user_wnd(h); return w ? w->task : 0; }
BOOL WINAPI IsIconic(HWND h) { wwnd *w = user_wnd(h); return w && (w->style & WS_MINIMIZE); }
BOOL WINAPI IsZoomed(HWND h) { wwnd *w = user_wnd(h); return w && (w->style & WS_MAXIMIZE); }

HWND WINAPI GetDesktopWindow(void) { return U.desktop ? U.desktop->h : 0; }
HWND WINAPI GetDesktopHwnd(void) { return GetDesktopWindow(); }

HWND WINAPI GetParent(HWND h)
{
    wwnd *w = user_wnd(h);
    if (!w)
        return 0;
    if (w->style & WS_CHILD)
        return w->parent ? w->parent->h : 0;
    return w->owner ? w->owner->h : 0;
}

HWND WINAPI SetParent(HWND h, HWND hp)
{
    wwnd *w = user_wnd(h), *p = hp ? user_wnd(hp) : U.desktop;
    if (!w || !p || w == U.desktop)
        return 0;
    HWND old = w->parent ? w->parent->h : 0;
    int vis = user_is_visible(w);
    if (vis)
        ShowWindow(h, SW_HIDE);
    RECT rc = w->rc;          /* keep screen position */
    unlink_wnd(w);
    w->parent = p;
    link_top(w);
    user_set_window_rect(w, &rc, 0);
    if (vis)
        ShowWindow(h, SW_SHOWNA);
    return old;
}

HWND WINAPI GetWindow(HWND h, UINT cmd)
{
    wwnd *w = user_wnd(h);
    if (!w)
        return 0;
    wwnd *r = NULL;
    switch (cmd) {
    case GW_CHILD: r = w->child; break;
    case GW_HWNDNEXT: r = w->next; break;
    case GW_HWNDFIRST: r = w->parent ? w->parent->child : NULL; break;
    case GW_HWNDLAST:
        r = w->parent ? w->parent->child : NULL;
        while (r && r->next)
            r = r->next;
        break;
    case GW_HWNDPREV:
        if (w->parent)
            for (wwnd *c = w->parent->child; c && c != w; c = c->next)
                r = c;
        break;
    case GW_OWNER: r = w->owner; break;
    }
    return r ? r->h : 0;
}

HWND WINAPI GetTopWindow(HWND h)
{
    wwnd *w = h ? user_wnd(h) : U.desktop;
    return w && w->child ? w->child->h : 0;
}

static int text_match(const char *a, const char *b) { return !lstrcmp(a ? a : "", b ? b : ""); }

/* a top-level window of the class (any task's, as the class's name is
 * Windows' atom for all) and the title */
HWND WINAPI FindWindow(LPCSTR klass, LPCSTR title)
{
    for (wwnd *w = U.desktop->child; w; w = w->next) {
        if (klass && (!w->cls || !class_is(w->cls, klass)))
            continue;
        if (title && !text_match(w->text, title))
            continue;
        return w->h;
    }
    return 0;
}

/* WS_EX_TOPMOST for the window and those it owns: the ones it owns stay
 * over it */
static void set_topmost(wwnd *w, int on)
{
    if (((w->exstyle & WS_EX_TOPMOST) != 0) == on)
        return;
    w->exstyle ^= WS_EX_TOPMOST;
    unlink_wnd(w);
    link_top(w);
    for (wwnd *t = U.desktop->child, *n; t; t = n) {
        n = t->next;
        if (t->owner == w && ((t->exstyle & WS_EX_TOPMOST) != 0) != on) {
            set_topmost(t, on);
            n = U.desktop->child;       /* the list is another now */
        }
    }
}

/* the shell's desktop window: at the bottom from now on (shell95.c) */
void user_set_shell_wnd(HWND h)
{
    wwnd *w = user_wnd(h);
    U.shell_wnd = h;
    if (w) {
        unlink_wnd(w);
        link_bottom(w);
    }
}

/* Windows 95's: among parent's children (0: the desktop's) after the
 * window after (0: from the first) */
HWND WINAPI FindWindowEx(HWND parent, HWND after, LPCSTR klass, LPCSTR title)
{
    wwnd *p = parent ? user_wnd(parent) : U.desktop, *a = after ? user_wnd(after) : NULL;
    if (!p || (after && (!a || a->parent != p)))
        return 0;
    for (wwnd *w = a ? a->next : p->child; w; w = w->next) {
        if (klass && (!w->cls || !class_is(w->cls, klass)))
            continue;
        if (title && !text_match(w->text, title))
            continue;
        return w->h;
    }
    return 0;
}

HWND WINAPI GetNextWindow(HWND h, UINT cmd) { return GetWindow(h, cmd); }

static void rect_to_parent(const wwnd *w, RECT *r);

/* how it is shown, and where it is when neither minimized nor maximized
 * (its parent's client coordinates); minimized and maximized positions are
 * WINN's own (-1) */
BOOL WINAPI GetWindowPlacement(HWND h, WINDOWPLACEMENT *wp)
{
    wwnd *w = user_wnd(h);
    if (!w || !wp)
        return FALSE;
    wp->length = sizeof(*wp);
    wp->flags = 0;
    wp->showCmd = !(w->style & WS_VISIBLE) ? SW_HIDE : (w->style & WS_MINIMIZE) ?
                  SW_SHOWMINIMIZED : (w->style & WS_MAXIMIZE) ? SW_SHOWMAXIMIZED : SW_SHOWNORMAL;
    wp->ptMinPosition.x = wp->ptMinPosition.y = -1;
    wp->ptMaxPosition.x = wp->ptMaxPosition.y = -1;
    if (w->style & (WS_MINIMIZE | WS_MAXIMIZE)) {
        wp->rcNormalPosition = w->normal;
    } else {
        wp->rcNormalPosition = w->rc;
        rect_to_parent(w, &wp->rcNormalPosition);
    }
    return TRUE;
}

BOOL WINAPI SetWindowPlacement(HWND h, const WINDOWPLACEMENT *wp)
{
    wwnd *w = user_wnd(h);
    if (!w || !wp)
        return FALSE;
    const RECT *r = &wp->rcNormalPosition;
    if (w->style & (WS_MINIMIZE | WS_MAXIMIZE))
        w->normal = *r;                 /* where it comes back to */
    else
        MoveWindow(h, r->left, r->top, r->right - r->left, r->bottom - r->top, TRUE);
    ShowWindow(h, (int)wp->showCmd);
    return TRUE;
}

/* to the front, as the Task List does (restore: from an icon) */
void WINAPI SwitchToThisWindow(HWND h, BOOL restore)
{
    if (!IsWindow(h))
        return;
    if (restore && IsIconic(h))
        ShowWindow(h, SW_RESTORE);
    SetActiveWindow(h);
}

/* no input device leaves extra information */
/* the extra information of the last message (SetMessageExtraInfo's) */
static LPARAM extra_info;
LONG WINAPI GetMessageExtraInfo(void) { return (LONG)extra_info; }

LPARAM WINAPI SetMessageExtraInfo(LPARAM info)
{
    LPARAM was = extra_info;
    extra_info = info;
    return was;
}

/* its arrows disabled or enabled (ESB_*): grey, not pressed (nc.c);
 * FALSE if nothing changed */
BOOL WINAPI EnableScrollBar(HWND h, int bar, UINT arrows)
{
    wwnd *w = user_wnd(h);
    if (!w || bar < SB_HORZ || bar > SB_BOTH)
        return FALSE;
    arrows &= ESB_DISABLE_BOTH;
    BOOL changed = FALSE;
    if (bar == SB_HORZ || bar == SB_BOTH) {
        changed |= w->hs.off != arrows;
        w->hs.off = arrows;
    }
    if (bar == SB_VERT || bar == SB_BOTH || bar == SB_CTL) {
        changed |= w->vs.off != arrows;
        w->vs.off = arrows;
    }
    if (changed)
        RedrawWindow(h, NULL, 0, bar == SB_CTL ? RDW_INVALIDATE : RDW_FRAME | RDW_INVALIDATE);
    return changed;
}

/* a visible top-level window that has an owner or is a pop-up */
BOOL WINAPI AnyPopup(void)
{
    for (wwnd *w = U.desktop->child; w; w = w->next)
        if ((w->style & WS_VISIBLE) && (w->owner || (w->style & WS_POPUP)))
            return TRUE;
    return FALSE;
}

/* the caption the other way (invert), or as it is; how it was drawn */
BOOL WINAPI FlashWindow(HWND h, BOOL invert)
{
    wwnd *w = user_wnd(h);
    if (!w)
        return FALSE;
    if (invert && user_toplevel(w) != U.active)
        user_shell_notify(HSHELL_FLASH, user_toplevel(w));
    BOOL was = w->active_frame;
    SendMessage(h, WM_NCACTIVATE, invert ? !was : user_toplevel(w) == U.active, 0);
    return was;
}

BOOL WINAPI CloseWindow(HWND h)
{
    wwnd *w = user_wnd(h);
    if (!w || (w->style & WS_CHILD))
        return FALSE;
    ShowWindow(h, SW_MINIMIZE);
    return TRUE;
}

BOOL WINAPI OpenIcon(HWND h)
{
    if (!IsWindow(h))
        return FALSE;
    if (IsIconic(h))
        ShowWindow(h, SW_SHOWNORMAL);
    return TRUE;
}

/* its pop-ups (top-level windows it owns) shown or hidden */
void WINAPI ShowOwnedPopups(HWND h, BOOL show)
{
    wwnd *o = user_wnd(h);
    for (wwnd *w = U.desktop->child, *n; o && w; w = n) {
        n = w->next;
        if (w->owner == o && (w->style & WS_POPUP) && !(w->style & WS_VISIBLE) == !!show)
            ShowWindow(w->h, show ? SW_SHOWNA : SW_HIDE);
    }
}

/* the window it owns that was active last: the active one, if it is */
HWND WINAPI GetLastActivePopup(HWND h)
{
    for (wwnd *w = U.active ? U.active->owner : NULL; w; w = w->owner)
        if (w->h == h)
            return U.active->h;
    return h;
}

/* One window at a time: its DCs (and its children's) draw nowhere while
 * it is locked (paint.c); unlocked, it is painted anew. */
BOOL WINAPI LockWindowUpdate(HWND h)
{
    wwnd *w = h ? user_wnd(h) : U.locked;
    if (!w || (h && U.locked))
        return FALSE;
    U.locked = h ? w : NULL;
    win_sys.vis_gen++;                  /* the DCs in use follow */
    if (!h)
        RedrawWindow(w->h, NULL, 0, RDW_INVALIDATE | RDW_ERASE | RDW_FRAME | RDW_ALLCHILDREN);
    return TRUE;
}

/* the positions of several windows at once: each set as it comes */
HDWP WINAPI BeginDeferWindowPos(int n) { (void)n; return 1; }

HDWP WINAPI DeferWindowPos(HDWP d, HWND h, HWND after, int x, int y, int cx, int cy,
                           UINT flags)
{
    return d && SetWindowPos(h, after, x, y, cx, cy, flags) ? d : 0;
}

BOOL WINAPI EndDeferWindowPos(HDWP d) { return d != 0; }

/* the system-modal window: the mouse and the keys for it (and the windows
 * it owns) alone, no switching to another (msg.c, nc.c) */
static HWND sys_modal;

HWND WINAPI SetSysModalWindow(HWND h)
{
    HWND old = GetSysModalWindow();
    sys_modal = IsWindow(h) ? h : 0;
    if (sys_modal)
        SetActiveWindow(sys_modal);
    return old;
}

HWND WINAPI GetSysModalWindow(void) { return IsWindow(sys_modal) ? sys_modal : 0; }

/* the input for one window only (and the windows it owns) */
static HWND input_lock;

BOOL WINAPI LockInput(HANDLE reserved, HWND h, BOOL lock)
{
    (void)reserved;
    if (lock && !IsWindow(h))
        return FALSE;
    input_lock = lock ? h : 0;
    return TRUE;
}

int user_sysmodal_blocks(const wwnd *w)
{
    HWND sm = GetSysModalWindow();
    if (!sm && IsWindow(input_lock))
        sm = input_lock;
    if (!sm || !w || w == U.desktop)
        return sm != 0;
    for (const wwnd *t = user_toplevel((wwnd *)w); t; t = t->owner)
        if (t->h == sm)
            return 0;
    return 1;
}

/* WINHELP.EXE: the running one is sent the request (WINHELP_N), else it
 * is started with it on its command line. HELP_KEY's, HELP_PARTIALKEY's,
 * HELP_COMMAND's data: a string; HELP_MULTIKEY's: a MULTIKEYHELP (its
 * keyword taken); HELP_SETINDEX and HELP_SETWINPOS: nothing to do. */
BOOL WINAPI WinHelp(HWND h, LPCSTR file, UINT cmd, DWORD data)
{
    HWND help = FindWindow(WINHELP_CLASS_N, NULL);
    if (cmd == HELP_QUIT) {
        if (help)
            PostMessage(help, WM_CLOSE, 0, 0);
        return TRUE;
    }
    if (cmd == HELP_SETINDEX || cmd == HELP_SETWINPOS)
        return TRUE;
    WINHELP_N r;
    memset(&r, 0, sizeof(r));
    r.cmd = cmd;
    r.data = data;
    lstrcpyn(r.file, cmd == HELP_HELPONHELP ? "WINHELP.HLP" : file ? file : "", sizeof(r.file));
    if ((cmd == HELP_KEY || cmd == HELP_PARTIALKEY || cmd == HELP_COMMAND) && data)
        lstrcpyn(r.text, (LPCSTR)(uintptr_t)data, sizeof(r.text));
    else if (cmd == HELP_MULTIKEY && data) {           /* size, the table's letter, the keyword */
        lstrcpyn(r.text, (LPCSTR)(uintptr_t)data + 3, sizeof(r.text));
        r.cmd = HELP_KEY;
    }
    if (help) {
        SendMessage(help, RegisterWindowMessage(WINHELP_MESSAGE_N), (WPARAM)h,
                    (LPARAM)(intptr_t)&r);
        return TRUE;
    }
    char line[420];
    switch (r.cmd) {
    case HELP_CONTEXT: wsprintf(line, "WINHELP.EXE %s -n %lu", r.file, (unsigned long)data); break;
    case HELP_CONTEXTPOPUP: wsprintf(line, "WINHELP.EXE %s -p -n %lu", r.file, (unsigned long)data); break;
    case HELP_KEY: case HELP_PARTIALKEY: wsprintf(line, "WINHELP.EXE %s -k %s", r.file, r.text); break;
    case HELP_COMMAND: wsprintf(line, "WINHELP.EXE %s -m %s", r.file, r.text); break;
    default: wsprintf(line, "WINHELP.EXE %s", r.file); break;
    }
    return WinExec(line, SW_SHOWNORMAL) >= 32;
}

BOOL WINAPI EnumWindows(WNDENUMPROC proc, LPARAM lp)
{
    for (wwnd *w = U.desktop->child, *n; w; w = n) {
        n = w->next;
        if (!proc(w->h, lp))
            return FALSE;
    }
    return TRUE;
}

static BOOL enum_children(wwnd *p, WNDENUMPROC proc, LPARAM lp)
{
    for (wwnd *w = p->child, *n; w; w = n) {
        n = w->next;
        HWND h = w->h;
        if (!proc(h, lp))
            return FALSE;
        if (user_wnd(h) && !enum_children(w, proc, lp))
            return FALSE;
    }
    return TRUE;
}

BOOL WINAPI EnumChildWindows(HWND hp, WNDENUMPROC proc, LPARAM lp)
{
    wwnd *p = user_wnd(hp);
    return p ? enum_children(p, proc, lp) : FALSE;
}

/* ---------------------------------------------------------------- non-client geometry */

int user_has_caption(DWORD style) { return (style & WS_CAPTION) == WS_CAPTION; }

int user_frame_width(DWORD style, DWORD exstyle)
{
    if (style & WS_THICKFRAME)
        return UM_FRAME;
    if ((exstyle & WS_EX_DLGMODALFRAME) || ((style & WS_DLGFRAME) && !(style & WS_BORDER)))
        return UM_FRAME;
    if (U.look95 && user_has_caption(style) && (exstyle & WS_EX_WINDOWEDGE))
        return UM_FRAME - 1;
    if (U.look95 && (exstyle & WS_EX_CLIENTEDGE) && !(style & WS_DLGFRAME))
        return 0;                       /* a control's: its edge is its border */
    if (style & (WS_BORDER | WS_DLGFRAME))
        return UM_BORDER;
    return 0;
}

int user_client_edge(DWORD exstyle)
{
    return !U.look95 ? 0 : exstyle & WS_EX_CLIENTEDGE ? 2 : exstyle & WS_EX_STATICEDGE ? 1 : 0;
}

/* The Windows 95 look's 3-pixel frame of a caption window that cannot be
 * sized: WINN's programs' and those for Windows 4.0. The others counted on
 * the line Windows 3.1 had there (their windows are that large) */
static DWORD window_edge(DWORD style, DWORD ex)
{
    return U.look95 && user_has_caption(style) && !(style & WS_THICKFRAME) &&
           task_current()->edges ? ex | WS_EX_WINDOWEDGE : ex;
}

static int own_icon(const wwnd *w) { return w->cls && !w->cls->wc.hIcon; }

/* own_icon: the class has no icon, so a minimized window draws its icon
 * itself: its client area is then the icon's place (as in Windows 3.x,
 * where the Clock keeps going as an icon) */
static void nc_calc(DWORD style, DWORD ex, int menu_h, int self_icon, const RECT *win, RECT *cl)
{
    *cl = *win;
    if (style & WS_MINIMIZE) {
        if (self_icon) {
            cl->left = win->left + (win->right - win->left - UM_ICON) / 2;
            cl->top = win->top + 2;
            cl->right = cl->left + UM_ICON;
            cl->bottom = cl->top + UM_ICON;
        } else {
            cl->right = cl->left;
            cl->bottom = cl->top;
        }
        return;
    }
    int f = user_frame_width(style, ex);
    InflateRect(cl, -f, -f);
    if (user_has_caption(style))
        cl->top += UM_CAPTION + 1;
    cl->top += menu_h;
    f = user_client_edge(ex);
    InflateRect(cl, -f, -f);
    if (style & WS_VSCROLL)
        cl->right -= UM_SCROLL - 1;
    if (style & WS_HSCROLL)
        cl->bottom -= UM_SCROLL - 1;
    if (cl->right < cl->left) cl->right = cl->left;
    if (cl->bottom < cl->top) cl->bottom = cl->top;
}

void user_nc_rects(const wwnd *w, RECT *client)
{
    nc_calc(w->style, w->exstyle, user_menu_bar_height(w), own_icon(w), &w->rc, client);
}

void WINAPI AdjustWindowRectEx(LPRECT rc, DWORD style, BOOL menu, DWORD ex)
{
    if (menu && !(style & WS_CHILD))
        rc->top -= UM_MENU + 1;
    int f = user_frame_width(style, window_edge(style, ex)) + user_client_edge(ex);
    InflateRect(rc, f, f);
    if (user_has_caption(style))
        rc->top -= UM_CAPTION + 1;
    if (style & WS_VSCROLL)
        rc->right += UM_SCROLL - 1;
    if (style & WS_HSCROLL)
        rc->bottom += UM_SCROLL - 1;
}

void WINAPI AdjustWindowRect(LPRECT rc, DWORD style, BOOL menu)
{
    AdjustWindowRectEx(rc, style, menu, 0);
}

void WINAPI GetWindowRect(HWND h, LPRECT rc)
{
    wwnd *w = user_wnd(h);
    if (w)
        *rc = w->rc;
    else
        SetRectEmpty(rc);
}

void WINAPI GetClientRect(HWND h, LPRECT rc)
{
    wwnd *w = user_wnd(h);
    SetRectEmpty(rc);
    if (w) {
        rc->right = w->client.right - w->client.left;
        rc->bottom = w->client.bottom - w->client.top;
    }
}

void WINAPI ClientToScreen(HWND h, LPPOINT pt)
{
    wwnd *w = user_wnd(h);
    if (w) {
        pt->x += w->client.left;
        pt->y += w->client.top;
    }
}

void WINAPI ScreenToClient(HWND h, LPPOINT pt)
{
    wwnd *w = user_wnd(h);
    if (w) {
        pt->x -= w->client.left;
        pt->y -= w->client.top;
    }
}

void WINAPI MapWindowPoints(HWND from, HWND to, LPPOINT pts, UINT n)
{
    wwnd *a = user_wnd(from), *b = user_wnd(to);
    int dx = (a ? a->client.left : 0) - (b ? b->client.left : 0);
    int dy = (a ? a->client.top : 0) - (b ? b->client.top : 0);
    for (UINT i = 0; i < n; i++) {
        pts[i].x += dx;
        pts[i].y += dy;
    }
}

/* ---------------------------------------------------------------- visibility */

static int clips_siblings(const wwnd *w)
{
    return !(w->style & WS_CHILD) || (w->style & WS_CLIPSIBLINGS);
}

/* A minimized icon has no rectangular background: only a self-painted
 * 32x32 client (e.g. Clock) must be protected against painting below it.
 * Ordinary icons are redrawn over the updated pixels after each GDI draw. */
static void subtract_window_coverage(wrgn *out, const wwnd *w)
{
    if (w->style & WS_MINIMIZE) {
        if (w->cls && !w->cls->wc.hIcon)
            wrgn_diff_rect(out, &w->client);
    } else {
        wrgn_diff_rect(out, &w->rc);
    }
}

/* Visible part of a window (or its client area) in screen coordinates. */
void user_vis_region(const wwnd *w, int client_only, wrgn *out)
{
    wrgn_clear(out);
    if (!user_is_visible(w))
        return;
    RECT r = client_only ? w->client : w->rc;
    wrgn_set_rect(out, &r);
    if (client_only && (w->style & WS_CLIPCHILDREN || w == U.desktop))
        for (const wwnd *c = w->child; c; c = c->next)
            if (c->style & WS_VISIBLE)
                subtract_window_coverage(out, c);
    for (const wwnd *cur = w; cur->parent && out->n; cur = cur->parent) {
        const wwnd *p = cur->parent;
        if (p != U.desktop)
            wrgn_and_rect(out, &p->client);
        if (clips_siblings(cur))
            for (const wwnd *s = p->child; s && s != cur; s = s->next)
                if (s->style & WS_VISIBLE)
                    subtract_window_coverage(out, s);
    }
}

static void add_update(wwnd *w, const wrgn *part, int erase)
{
    if (!part->n)
        return;
    wrgn_or(&w->update, &w->update, part);
    if (erase)
        w->erase = 1;
    /* does it reach outside the client area? */
    for (int i = 0; i < part->n && !w->ncpaint; i++) {
        RECT x;
        if (!IntersectRect(&x, &part->r[i], &w->client) || !EqualRect(&x, &part->r[i]))
            w->ncpaint = 1;
    }
}

static void inval_walk(wwnd *w, const wrgn *r, wrgn *tmp, wrgn *part)
{
    for (; w; w = w->next) {
        if (!(w->style & WS_VISIBLE))
            continue;
        RECT x;
        if (!IntersectRect(&x, &w->rc, &r->box))
            continue;
        user_vis_region(w, 0, tmp);
        wrgn_and(part, tmp, r);
        add_update(w, part, 1);
        inval_walk(w->child, r, tmp, part);
    }
}

/* Screen area exposed: everything visible there repaints. */
void user_invalidate_screen(const wrgn *r)
{
    if (U.shutting_down || !r->n || !U.desktop)
        return;
    user_menu_not_kept(NULL, r);
    wrgn tmp, part;
    wrgn_init(&tmp);
    wrgn_init(&part);
    user_vis_region(U.desktop, 0, &tmp);
    wrgn_and(&part, &tmp, r);
    add_update(U.desktop, &part, 1);
    inval_walk(U.desktop->child, r, &tmp, &part);
    wrgn_free(&tmp);
    wrgn_free(&part);
}

/* r in screen coordinates, already limited to what the caller wants. */
void user_invalidate(wwnd *w, const wrgn *r, int erase, int children)
{
    if (U.shutting_down)
        return;
    user_menu_not_kept(w, r);
    wrgn vis, part;
    wrgn_init(&vis);
    wrgn_init(&part);
    user_vis_region(w, 0, &vis);
    wrgn_and(&part, &vis, r);
    add_update(w, &part, erase);
    if (children || !(w->style & WS_CLIPCHILDREN))
        for (wwnd *c = w->child; c; c = c->next)
            if (c->style & WS_VISIBLE)
                user_invalidate(c, r, erase, children);
    wrgn_free(&vis);
    wrgn_free(&part);
}

void user_validate(wwnd *w, const wrgn *r)
{
    if (!r) {
        wrgn_clear(&w->update);
        w->erase = 0;
        w->ncpaint = 0;
        return;
    }
    wrgn_diff(&w->update, &w->update, r);
    if (!w->update.n)
        w->erase = 0;
}

/* ---------------------------------------------------------------- hit testing */

static wwnd *child_at(wwnd *p, int x, int y, wwnd *skip)
{
    POINT pt = { x, y };
    for (wwnd *c = p->child; c; c = c->next) {
        if (!(c->style & WS_VISIBLE) || c == skip || !PtInRect(&c->rc, pt))
            continue;
        return c;
    }
    return NULL;
}

/* Deepest visible window at a screen point; *hit gets its NCHITTEST.
 * HTTRANSPARENT windows (group boxes) pass the point to the next sibling. */
wwnd *user_window_from_point(int x, int y, int *hit)
{
    wwnd *p = U.desktop, *found = U.desktop;
    POINT pt = { x, y };
    wwnd *skip = NULL;
    for (;;) {
        wwnd *c = child_at(p, x, y, skip);
        if (!c)
            break;
        if (c->style & WS_DISABLED) {
            found = c;
            *hit = HTERROR;
            return found;
        }
        found = c;
        if (!PtInRect(&c->client, pt) || (c->style & WS_MINIMIZE))
            break;
        p = c;
        skip = NULL;
    }
    int ht = (int)SendMessage(found->h, WM_NCHITTEST, 0, MAKELPARAM(x, y));
    if (ht == HTTRANSPARENT && found->parent) {
        /* look again among the siblings below it */
        wwnd *par = found->parent;
        for (wwnd *s = found->next; s; s = s->next) {
            if ((s->style & WS_VISIBLE) && PtInRect(&s->rc, pt)) {
                found = s;
                ht = (int)SendMessage(s->h, WM_NCHITTEST, 0, MAKELPARAM(x, y));
                if (ht != HTTRANSPARENT)
                    break;
            }
        }
        if (ht == HTTRANSPARENT) {
            found = par;
            ht = (int)SendMessage(par->h, WM_NCHITTEST, 0, MAKELPARAM(x, y));
        }
    }
    *hit = ht;
    return found;
}

HWND WINAPI WindowFromPoint(POINT pt)
{
    int hit;
    wwnd *w = user_window_from_point(pt.x, pt.y, &hit);
    return w ? w->h : 0;
}

HWND WINAPI ChildWindowFromPoint(HWND hp, POINT pt)
{
    wwnd *p = user_wnd(hp);
    if (!p)
        return 0;
    POINT s = { pt.x + p->client.left, pt.y + p->client.top };
    if (!PtInRect(&p->rc, s))
        return 0;
    for (wwnd *c = p->child; c; c = c->next)
        if (PtInRect(&c->rc, s))
            return c->h;
    return hp;
}

/* ---------------------------------------------------------------- geometry changes */

static void offset_tree(wwnd *w, int dx, int dy)
{
    for (wwnd *c = w->child; c; c = c->next) {
        OffsetRect(&c->rc, dx, dy);
        OffsetRect(&c->client, dx, dy);
        wrgn_offset(&c->update, dx, dy);
        offset_tree(c, dx, dy);
    }
}

/* New window rectangle in screen coordinates; client follows. */
void user_set_window_rect(wwnd *w, const RECT *rc, UINT flags)
{
    (void)flags;
    RECT oc = w->client;
    win_sys.vis_gen++;
    w->rc = *rc;
    nc_calc(w->style, w->exstyle, user_menu_bar_height(w), own_icon(w), &w->rc, &w->client);
    int dx = w->client.left - oc.left, dy = w->client.top - oc.top;
    if (dx || dy)
        offset_tree(w, dx, dy);
    wrgn_clear(&w->update);
}

static void rect_to_parent(const wwnd *w, RECT *r)
{
    if (w->parent && w->parent != U.desktop)
        OffsetRect(r, -w->parent->client.left, -w->parent->client.top);
}

/* A window that was only moved, by dx, dy: what was seen of it before (old,
 * the icons in front not) and is seen now (nw) is copied on the screen, not
 * painted again, as Windows does; rest: what is left to paint. */
static void copy_moved(wwnd *w, const wrgn *old, const wrgn *nw, int dx, int dy, wrgn *rest)
{
    wrgn dst;
    wrgn_init(&dst);
    wrgn_copy(&dst, old);
    wrgn_and_rect(&dst, &U.desktop->rc);        /* what was past the screen's edge is not there */
    for (const wwnd *s = w->parent->child; s; s = s->next)
        if (s != w && (s->style & WS_VISIBLE) && (s->style & WS_MINIMIZE))
            wrgn_diff_rect(&dst, &s->rc);
    wrgn_offset(&dst, dx, dy);
    wrgn_and(&dst, &dst, nw);
    HDC dc = dst.n ? user_get_dc(w, 1, &dst) : 0;
    if (dc) {
        BitBlt(dc, 0, 0, w->rc.right - w->rc.left, w->rc.bottom - w->rc.top, dc, -dx, -dy,
               SRCCOPY);
        DeleteDC(dc);
        wrgn_diff(rest, nw, &dst);
    } else {
        wrgn_copy(rest, nw);
    }
    wrgn_free(&dst);
}

BOOL WINAPI SetWindowPos(HWND h, HWND after, int x, int y, int cx, int cy, UINT flags)
{
    wwnd *w = user_wnd(h);
    if (!w || w == U.desktop)
        return FALSE;
    RECT cur = w->rc;
    rect_to_parent(w, &cur);
    if (flags & SWP_NOMOVE) { x = cur.left; y = cur.top; }
    if (flags & SWP_NOSIZE) { cx = cur.right - cur.left; cy = cur.bottom - cur.top; }
    if (cx < 0) cx = 0;
    if (cy < 0) cy = 0;

    WINDOWPOS wp = { h, after, x, y, cx, cy, flags };
    SendMessage(h, WM_WINDOWPOSCHANGING, 0, (LPARAM)(intptr_t)&wp);
    x = wp.x; y = wp.y; cx = wp.cx; cy = wp.cy;

    int was_vis = user_is_visible(w);
    wrgn old;
    wrgn_init(&old);
    if (was_vis)
        user_vis_region(w, 0, &old);

    /* geometry */
    RECT nr = { x, y, x + cx, y + cy };
    if (w->parent && w->parent != U.desktop)
        OffsetRect(&nr, w->parent->client.left, w->parent->client.top);
    int moved = nr.left != w->rc.left || nr.top != w->rc.top;
    int sized = (nr.right - nr.left) != (w->rc.right - w->rc.left) ||
                (nr.bottom - nr.top) != (w->rc.bottom - w->rc.top);
    int geo = moved || sized || (flags & SWP_FRAMECHANGED);
    int dx = nr.left - w->rc.left, dy = nr.top - w->rc.top;
    int copy = moved && !sized && was_vis && w->parent == U.desktop && !U.locked &&
               !(w->style & WS_MINIMIZE) &&
               !(flags & (SWP_FRAMECHANGED | SWP_NOREDRAW | SWP_NOCOPYBITS | SWP_HIDEWINDOW));
    wrgn pending;                       /* yet to be painted: that moves along */
    wrgn_init(&pending);
    wwnd *caret = copy ? user_caret_within(w) : NULL;
    if (copy) {
        wrgn_copy(&pending, &w->update);
        wrgn_offset(&pending, dx, dy);
        if (caret)
            user_caret_hide_for_paint(caret);
    }
    if (geo)
        user_set_window_rect(w, &nr, flags);

    /* z-order */
    int zchg = 0;
    if (!(flags & SWP_NOZORDER) && w->parent) {
        wwnd *a = NULL;
        if (after == HWND_BOTTOM) {
            if (!(w->style & WS_CHILD))
                set_topmost(w, 0);
            unlink_wnd(w);
            link_bottom(w);
            zchg = 1;
        } else if (!(w->style & WS_CHILD) &&
                   ((after == HWND_TOPMOST && !(w->exstyle & WS_EX_TOPMOST)) ||
                    (after == HWND_NOTOPMOST && (w->exstyle & WS_EX_TOPMOST)))) {
            set_topmost(w, after == HWND_TOPMOST);
            zchg = 1;
        } else if (after == HWND_NOTOPMOST && !(w->style & WS_CHILD)) {
            /* not on top of all: it stays where it is */
        } else if (after == HWND_TOP || after == HWND_TOPMOST || after == HWND_NOTOPMOST) {
            if (!is_top(w)) {
                unlink_wnd(w);
                link_top(w);
                zchg = 1;
            }
        } else if ((a = user_wnd(after)) && a->parent == w->parent && a != w) {
            if (layer(a) < layer(w) && !(w->style & WS_CHILD))
                set_topmost(w, 0);      /* behind one that is not: neither is it */
            unlink_wnd(w);
            if (layer(a) > layer(w))
                link_top(w);
            else
                link_after(w, a);
            zchg = 1;
        }
    }

    if (flags & SWP_SHOWWINDOW)
        w->style |= WS_VISIBLE;
    if (flags & SWP_HIDEWINDOW)
        w->style &= ~WS_VISIBLE;
    if (flags & (SWP_SHOWWINDOW | SWP_HIDEWINDOW))
        win_sys.vis_gen++;
    int now_vis = user_is_visible(w);
    if (was_vis != now_vis)
        user_shell_notify(now_vis ? HSHELL_WINDOWCREATED : HSHELL_WINDOWDESTROYED, w);

    if (!(flags & SWP_NOREDRAW) && (geo || zchg || was_vis != now_vis)) {
        wrgn nw;
        wrgn_init(&nw);
        if (now_vis)
            user_vis_region(w, 0, &nw);
        /* others: what w no longer covers */
        wrgn exposed;
        wrgn_init(&exposed);
        wrgn_diff(&exposed, &old, &nw);
        /* Moving into minimized form uncovers the entire old window,
         * including the area inside the new icon's transparent bounds. */
        if (now_vis && (w->style & WS_MINIMIZE))
            wrgn_or(&exposed, &exposed, &nw);
        user_invalidate_screen(&exposed);
        /* w itself: everything after a size, newly uncovered otherwise */
        if (now_vis) {
            wrgn mine;
            wrgn_init(&mine);
            if (copy) {
                copy_moved(w, &old, &nw, dx, dy, &mine);
                wrgn_and(&pending, &pending, &nw);
                add_update(w, &pending, w->erase);
                user_invalidate(w, &mine, 1, 1);
            } else if (geo || !was_vis) {
                RECT all = w->rc;
                wrgn_set_rect(&mine, &all);
                user_invalidate(w, &mine, 1, 1);
            } else {
                wrgn_diff(&mine, &nw, &old);
                user_invalidate(w, &mine, 1, 1);
            }
            wrgn_free(&mine);
        }
        wrgn_free(&exposed);
        wrgn_free(&nw);
    }
    wrgn_free(&old);
    wrgn_free(&pending);
    if (caret)
        user_caret_restore(caret);

    if (geo) {
        RECT c = w->client;
        rect_to_parent(w, &c);
        if (moved)
            user_tell(h, WM_MOVE, 0, MAKELPARAM(c.left, c.top));
        if (sized || (flags & SWP_FRAMECHANGED)) {
            WPARAM t = (w->style & WS_MAXIMIZE) ? SIZE_MAXIMIZED :
                       (w->style & WS_MINIMIZE) ? SIZE_MINIMIZED : SIZE_RESTORED;
            user_tell(h, WM_SIZE, t, MAKELPARAM(c.right - c.left, c.bottom - c.top));
        }
    }
    wp.x = x; wp.y = y; wp.cx = cx; wp.cy = cy;
    SendMessage(h, WM_WINDOWPOSCHANGED, 0, (LPARAM)(intptr_t)&wp);
    return TRUE;
}

BOOL WINAPI MoveWindow(HWND h, int x, int y, int cx, int cy, BOOL repaint)
{
    return SetWindowPos(h, 0, x, y, cx, cy, SWP_NOZORDER | SWP_NOACTIVATE |
                        (repaint ? 0 : SWP_NOREDRAW));
}

/* Raise owners before their popups, oldest popup first.  Raising the
 * newest first reverses z-order and leaves a modal popup behind an older,
 * disabled dialog.  Repeat recursively for dialogs owned by dialogs. */
void user_bring_to_top(wwnd *w)
{
    if (!w || !w->parent)
        return;
    SetWindowPos(w->h, HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    if (w->style & WS_CHILD)
        return;
    for (;;) {
        wwnd *lowest = NULL;
        int below_owner = 0;
        for (wwnd *o = U.desktop->child; o; o = o->next) {
            if (o == w)
                below_owner = 1;
            else if (below_owner && o->owner == w)
                lowest = o;
        }
        if (!lowest)
            break;
        user_bring_to_top(lowest);
    }
}

/* The unowned top-level window a window belongs with (itself, or the owner
 * of its owner ...): what the switching lists show. */
wwnd *user_root_owner(wwnd *w)
{
    while (w && w->owner)
        w = w->owner;
    return w;
}

/* The window that takes the activation for w: w, or while a modal dialog
 * (a MessageBox) has disabled it, that dialog, or the one that disabled
 * the dialog in turn (Windows: GetLastActivePopup). */
wwnd *user_enabled_popup(wwnd *w)
{
    while (w && (w->style & WS_DISABLED)) {
        wwnd *p = NULL;
        for (wwnd *t = U.desktop->child; t && !p; t = t->next)
            if (t->owner == w && user_is_visible(t))
                p = t;
        if (!p)
            break;
        w = p;
    }
    return w;
}

/* Switching to an application (Alt+Tab, Alt+Esc, a click on its disabled
 * window): its window comes up with the windows it owns over it, the
 * dialog it waits for, if any, is activated, and a minimized one is
 * restored. */
void user_switch_to(wwnd *w)
{
    w = user_root_owner(w);
    if (!w || !IsWindow(w->h))
        return;
    user_bring_to_top(w);
    SetActiveWindow(user_enabled_popup(w)->h);
    if ((w->style & WS_MINIMIZE) && IsWindow(w->h))
        SendMessage(w->h, WM_SYSCOMMAND, SC_RESTORE, 0);
}

BOOL WINAPI BringWindowToTop(HWND h)
{
    wwnd *w = user_wnd(h);
    if (!w)
        return FALSE;
    if (!(w->style & WS_CHILD))
        SetActiveWindow(h);
    else
        user_bring_to_top(w);
    return TRUE;
}

/* ---------------------------------------------------------------- activation and focus */

HWND WINAPI GetActiveWindow(void) { return U.active ? U.active->h : 0; }
HWND WINAPI GetFocus(void) { return U.focus ? U.focus->h : 0; }

static int can_activate(wwnd *w)
{
    return w && w != U.desktop && !(w->style & WS_CHILD) && user_is_visible(w) &&
           !(w->style & WS_DISABLED);
}

HWND WINAPI SetActiveWindow(HWND h)
{
    wwnd *w = user_wnd(h);
    HWND old = U.active ? U.active->h : 0;
    if (w)
        w = user_toplevel(w);
    if (w == U.active) {
        if (w)
            user_bring_to_top(w);
        return old;
    }
    if (w) {                            /* the CBT hook may refuse it */
        CBTACTIVATESTRUCT ca = { FALSE, old };
        if (user_hook(WH_CBT, HCBT_ACTIVATE, (WPARAM)w->h, (LPARAM)(intptr_t)&ca) ||
            !IsWindow(w->h) || w == U.active)
            return w == U.active ? old : 0;
    }
    wwnd *o = U.active;
    if (o) {
        SendMessage(o->h, WM_NCACTIVATE, FALSE, 0);
        SendMessage(o->h, WM_ACTIVATE, WA_INACTIVE, MAKELPARAM(w ? w->h : 0, 0));
    }
    U.active = w;
    if (U.focus && (!w || user_toplevel(U.focus) != w)) {
        wwnd *f = U.focus;
        U.focus = NULL;
        SendMessage(f->h, WM_KILLFOCUS, 0, 0);
    }
    if (w) {
        user_bring_to_top(w);
        SendMessage(w->h, WM_NCACTIVATE, TRUE, 0);
        SendMessage(w->h, WM_ACTIVATE, WA_ACTIVE, MAKELPARAM(old, (w->style & WS_MINIMIZE) ? 1 : 0));
    }
    user_shell_notify(HSHELL_WINDOWACTIVATED, U.active);
    return old;
}

/* a window the activation goes to by itself: not the shell's, a tool's,
 * the taskbar */
static int takes_turn(wwnd *t)
{
    return can_activate(t) && t->h != U.shell_wnd &&
           !(t->exstyle & (WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE));
}

/* After the active window went away: next visible top-level window. */
static void activate_other(wwnd *gone)
{
    wwnd *cand = NULL;
    if (gone && gone->owner && can_activate(gone->owner))
        cand = gone->owner;
    /* an open window first; when only icons are left, a window just
     * minimized stays active as its icon */
    for (wwnd *t = U.desktop->child; !cand && t; t = t->next)
        if (t != gone && takes_turn(t) && !(t->style & WS_MINIMIZE))
            cand = t;
    if (!cand && can_activate(user_wnd(U.shell_wnd)))
        cand = user_wnd(U.shell_wnd);   /* its icons are not on the screen */
    int alive = gone && !gone->destroying && IsWindow(gone->h);
    if (!cand && alive && can_activate(gone))
        return;
    for (wwnd *t = U.desktop->child; !cand && t; t = t->next)
        if (t != gone && can_activate(t))
            cand = t;
    /* a window still there hears that it lost the activation */
    if (U.active == gone && !alive)
        U.active = NULL;
    SetActiveWindow(cand ? cand->h : 0);
}

HWND WINAPI SetFocus(HWND h)
{
    wwnd *w = user_wnd(h);
    HWND old = U.focus ? U.focus->h : 0;
    if (w == U.focus)
        return old;
    if (user_hook(WH_CBT, HCBT_SETFOCUS, (WPARAM)h, (LPARAM)old) ||
        (w && !IsWindow(h)))           /* the CBT hook refused it */
        return 0;
    if (w) {
        wwnd *top = user_toplevel(w);
        if (top != U.active)
            SetActiveWindow(top->h);
        if (U.focus == w)
            return old;
    }
    wwnd *o = U.focus;
    U.focus = w;
    if (o && IsWindow(o->h))
        SendMessage(o->h, WM_KILLFOCUS, w ? w->h : 0, 0);
    if (w && U.focus == w)
        SendMessage(w->h, WM_SETFOCUS, old, 0);
    if (w && U.focus == w)
        user_dlg_focus_changed(w);
    return old;
}

BOOL WINAPI EnableWindow(HWND h, BOOL enable)
{
    wwnd *w = user_wnd(h);
    if (!w)
        return FALSE;
    BOOL was_disabled = (w->style & WS_DISABLED) != 0;
    if (enable && was_disabled) {
        w->style &= ~WS_DISABLED;
        SendMessage(h, WM_ENABLE, TRUE, 0);
    } else if (!enable && !was_disabled) {
        SendMessage(h, WM_CANCELMODE, 0, 0);
        w->style |= WS_DISABLED;
        if (U.focus && (U.focus == w || IsChild(h, U.focus->h)))
            SetFocus(0);
        if (U.capture == w)
            ReleaseCapture();
        SendMessage(h, WM_ENABLE, FALSE, 0);
    }
    return was_disabled;
}

HWND WINAPI SetCapture(HWND h)
{
    HWND old = U.capture ? U.capture->h : 0;
    U.capture = user_wnd(h);
    return old;
}

void WINAPI ReleaseCapture(void) { U.capture = NULL; }
HWND WINAPI GetCapture(void) { return U.capture ? U.capture->h : 0; }

/* ---------------------------------------------------------------- show */

/* Width of a minimized window: the standard one, or wider when a word of
 * the title would not fit (titles wrap at spaces, never inside a word). */
static int icon_width(wwnd *w)
{
    int width = UM_ICONW;
    const char *t = w->text;
    if (!t)
        return width;
    HDC dc = GetDC(0);
    while (*t) {
        while (*t == ' ')
            t++;
        int n = 0;
        while (t[n] && t[n] != ' ')
            n++;
        if (n) {
            SIZE sz;
            GetTextExtentPoint(dc, t, n, &sz);
            if (sz.cx + 4 > width)
                width = sz.cx + 4;
        }
        t += n;
    }
    ReleaseDC(0, dc);
    return width > 3 * UM_ICONW ? 3 * UM_ICONW : width;
}

/* Where a window being minimized goes: the first place in the rows at the
 * bottom of the screen (of the parent's client area for a child) where it
 * covers no other icon. Icons only overlap when moved there by hand. */
void user_icon_slot(wwnd *w, RECT *r)
{
    wwnd *p = (w->style & WS_CHILD) && w->parent ? w->parent : U.desktop;
    int ox = 0, oy = 0;
    RECT area;
    user_work_area(&area);
    int sw = area.right, sh = area.bottom;
    if (U.hide_min && p == U.desktop) { /* off the screen: it is in the taskbar */
        SetRect(r, 3000, 3000, 3000 + UM_ICONW, 3000 + UM_ICONH);
        return;
    }
    if (p != U.desktop) {
        ox = p->client.left;
        oy = p->client.top;
        sw = p->client.right - p->client.left;
        sh = p->client.bottom - p->client.top;
    }
    int width = icon_width(w);
    int dx = UM_ICONW + UM_ICONGAP, dy = UM_ICONH + UM_ICONGAP;
    int per_row = (sw - UM_ICONGAP) / dx;
    if (per_row < 1)
        per_row = 1;
    for (int k = 0; k < 256; k++) {
        /* centred on its place in the grid, kept inside the area */
        int cx = UM_ICONGAP + (k % per_row) * dx + UM_ICONW / 2;
        r->left = cx - width / 2;
        if (r->left < UM_ICONGAP / 2)
            r->left = UM_ICONGAP / 2;
        if (r->left + width > sw)
            r->left = sw - width;
        r->top = sh - dy - (k / per_row) * dy;
        r->right = r->left + width;
        r->bottom = r->top + UM_ICONH;
        int taken = 0;
        for (wwnd *t = p->child; t && !taken; t = t->next) {
            if (t == w || !(t->style & WS_MINIMIZE) || !(t->style & WS_VISIBLE))
                continue;
            RECT o = t->rc, x;
            OffsetRect(&o, -ox, -oy);
            InflateRect(&o, UM_ICONGAP / 2, UM_ICONGAP / 2);
            taken = IntersectRect(&x, &o, r);
        }
        if (!taken)
            return;
    }
}

/* where the window goes as it is maximized, by its own word if it has one */
static void maximized_place(wwnd *w, MINMAXINFO *mm)
{
    RECT r;
    user_work_area(&r);
    if (w->style & WS_CHILD)
        GetClientRect(w->parent->h, &r);
    int fw = user_frame_width(w->style, w->exstyle);
    InflateRect(&r, fw, fw);
    memset(mm, 0, sizeof(*mm));
    mm->ptMaxSize.x = r.right - r.left; mm->ptMaxSize.y = r.bottom - r.top;
    mm->ptMaxPosition.x = r.left; mm->ptMaxPosition.y = r.top;
    mm->ptMaxTrackSize = mm->ptMaxSize;
    SendMessage(w->h, WM_GETMINMAXINFO, 0, (LPARAM)(intptr_t)mm);
}

/* The work area is another one: the maximized windows as large as it, the
 * icons at its foot; a window's caption is not under a bar at the top */
void user_work_area_changed(void)
{
    HWND list[32];
    int n = 0;
    RECT area;
    user_work_area(&area);
    for (wwnd *w = U.desktop->child; w && n < 32; w = w->next)
        if ((w->style & WS_VISIBLE) &&
            ((w->style & WS_MAXIMIZE) || ((w->style & WS_MINIMIZE) && !U.hide_min) ||
             (!(w->style & WS_MINIMIZE) && user_has_caption(w->style) && w->rc.top < area.top &&
              w->rc.bottom > 0)))
            list[n++] = w->h;
    while (n-- > 0) {
        wwnd *w = user_wnd(list[n]);
        RECT r;
        MINMAXINFO mm;
        if (!w)
            continue;
        if (w->style & WS_MINIMIZE) {
            user_icon_slot(w, &r);
        } else if (!(w->style & WS_MAXIMIZE)) {
            r = w->rc;
            OffsetRect(&r, 0, area.top - r.top);
        } else {
            maximized_place(w, &mm);
            SetRect(&r, mm.ptMaxPosition.x, mm.ptMaxPosition.y, mm.ptMaxPosition.x + mm.ptMaxSize.x,
                    mm.ptMaxPosition.y + mm.ptMaxSize.y);
        }
        SetWindowPos(list[n], 0, r.left, r.top, r.right - r.left, r.bottom - r.top,
                     SWP_NOZORDER | SWP_NOACTIVATE);
    }
}

static BOOL show_window(HWND h, int cmd)
{
    wwnd *w = user_wnd(h);
    if (!w || w == U.desktop)
        return FALSE;
    BOOL was = (w->style & WS_VISIBLE) != 0;
    UINT f = SWP_NOZORDER | SWP_NOMOVE | SWP_NOSIZE;
    int activate = 0;
    switch (cmd) {
    case SW_HIDE:
        if (!was)
            return FALSE;
        SendMessage(h, WM_SHOWWINDOW, FALSE, 0);
        SetWindowPos(h, 0, 0, 0, 0, 0, f | SWP_NOACTIVATE | SWP_HIDEWINDOW);
        if (U.focus && (U.focus == w || IsChild(h, U.focus->h)))
            SetFocus(w->parent && w->parent != U.desktop ? w->parent->h : 0);
        if (U.active == w)
            activate_other(w);
        return was;
    case SW_SHOWMINIMIZED:
    case SW_MINIMIZE:
    case SW_SHOWMINNOACTIVE:
        if (!(w->style & WS_MINIMIZE)) {
            if (!(w->style & WS_MAXIMIZE)) {
                w->normal = w->rc;
                rect_to_parent(w, &w->normal);
            }
            RECT r;
            user_icon_slot(w, &r);
            w->style |= WS_MINIMIZE;
            w->style &= ~WS_MAXIMIZE;
            SetWindowPos(h, 0, r.left, r.top, r.right - r.left, r.bottom - r.top,
                         SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
        }
        if (!was)
            SendMessage(h, WM_SHOWWINDOW, TRUE, 0);
        SetWindowPos(h, 0, 0, 0, 0, 0, f | SWP_NOACTIVATE | SWP_SHOWWINDOW);
        if (U.active == w && cmd == SW_MINIMIZE)
            activate_other(w);
        return was;
    case SW_SHOWMAXIMIZED: {
        if (!(w->style & (WS_MAXIMIZE | WS_MINIMIZE))) {
            w->normal = w->rc;
            rect_to_parent(w, &w->normal);
        }
        w->style |= WS_MAXIMIZE;
        w->style &= ~WS_MINIMIZE;
        MINMAXINFO mm;
        maximized_place(w, &mm);
        if (!was)
            SendMessage(h, WM_SHOWWINDOW, TRUE, 0);
        SetWindowPos(h, 0, mm.ptMaxPosition.x, mm.ptMaxPosition.y, mm.ptMaxSize.x, mm.ptMaxSize.y,
                     SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED | SWP_SHOWWINDOW);
        activate = 1;
        break;
    }
    case SW_RESTORE:
    case SW_SHOWNORMAL:
        if (w->style & (WS_MAXIMIZE | WS_MINIMIZE)) {
            w->style &= ~(WS_MAXIMIZE | WS_MINIMIZE);
            RECT r = w->normal;
            if (!was)
                SendMessage(h, WM_SHOWWINDOW, TRUE, 0);
            SetWindowPos(h, 0, r.left, r.top, r.right - r.left, r.bottom - r.top,
                         SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED | SWP_SHOWWINDOW);
            activate = 1;
            break;
        }
        /* fall through */
    case SW_SHOW:
    case SW_SHOWNOACTIVATE:
    case SW_SHOWNA:
        if (!was) {
            SendMessage(h, WM_SHOWWINDOW, TRUE, 0);
            SetWindowPos(h, 0, 0, 0, 0, 0, f | SWP_NOACTIVATE | SWP_SHOWWINDOW);
        }
        activate = cmd == SW_SHOW || cmd == SW_SHOWNORMAL || cmd == SW_RESTORE;
        break;
    default:
        return was;
    }
    if (activate && !(w->style & WS_CHILD))
        SetActiveWindow(h);
    return was;
}

/* An overlapped window has its first WM_SIZE and WM_MOVE here, as in
 * Windows: not from CreateWindow (a program makes what they need in
 * between: Solitaire its game) */
BOOL WINAPI ShowWindow(HWND h, int cmd)
{
    wwnd *w = user_wnd(h);
    if (cmd == 10)                      /* Win32's SW_SHOWDEFAULT: as it was started */
        cmd = SW_SHOWNORMAL;
    else if (cmd == 11)                 /* SW_FORCEMINIMIZE */
        cmd = SW_MINIMIZE;
    /* minimized, maximized, restored: the CBT hook may refuse it */
    if (w && (cmd == SW_MINIMIZE || cmd == SW_SHOWMINIMIZED || cmd == SW_SHOWMINNOACTIVE ||
              cmd == SW_SHOWMAXIMIZED || cmd == SW_RESTORE) &&
        user_hook(WH_CBT, HCBT_MINMAX, (WPARAM)h, (LPARAM)cmd))
        return (w = user_wnd(h)) != NULL && (w->style & WS_VISIBLE) != 0;
    const DWORD icon = w ? w->style & WS_MINIMIZE : 0;
    BOOL was = show_window(h, cmd);
    w = user_wnd(h);
    if (w && (w->style & WS_MINIMIZE) != icon)
        user_shell_notify(HSHELL_REDRAW, w);    /* its button is pressed, or not */
    if (w && w->need_size && !w->destroying) {
        w->need_size = 0;
        RECT c = w->client;
        rect_to_parent(w, &c);
        WPARAM t = (w->style & WS_MAXIMIZE) ? SIZE_MAXIMIZED :
                   (w->style & WS_MINIMIZE) ? SIZE_MINIMIZED : SIZE_RESTORED;
        user_tell(h, WM_SIZE, t, MAKELPARAM(c.right - c.left, c.bottom - c.top));
        user_tell(h, WM_MOVE, 0, MAKELPARAM(c.left, c.top));
    }
    return was;
}

/* ---------------------------------------------------------------- create / destroy */

static BOOL destroy_window(HWND h);

static int cascade;

HWND WINAPI CreateWindowEx(DWORD ex, LPCSTR klass, LPCSTR title, DWORD style,
                           int x, int y, int cx, int cy, HWND hparent, HMENU menu,
                           HINSTANCE inst, LPVOID param)
{
    wclass *c = user_find_class(klass);
    if (!c)
        return 0;
    wwnd *parent = NULL, *owner = NULL;
    if (style & WS_CHILD) {
        parent = user_wnd(hparent);
        if (!parent)
            return 0;
    } else {
        parent = U.desktop;
        owner = hparent ? user_toplevel(user_wnd(hparent)) : NULL;
    }

    wwnd *w = (wwnd *)win_alloc(sizeof(*w));
    if (!w)
        return 0;
    HWND h = win_handle_alloc(WOBJ_WINDOW, w);
    if (!h) {
        win_free(w);
        return 0;
    }
    w->h = h;
    w->cls = c;
    w->proc = c->wc.lpfnWndProc;
    w->exstyle = window_edge(style & (WS_CHILD | WS_POPUP) ? style : style | WS_CAPTION, ex);
    if (owner && (owner->exstyle & WS_EX_TOPMOST))
        w->exstyle |= WS_EX_TOPMOST;    /* over its owner, wherever that is */
    w->parent = parent;
    w->owner = owner;
    w->inst = inst;
    w->id = (style & WS_CHILD) ? (UINT)menu : 0;
    w->menu = (style & WS_CHILD) ? 0 : menu;
    w->task = (style & WS_CHILD) ? parent->task : task_current()->h;
    w->cb_extra = c->wc.cbWndExtra;
    if (w->cb_extra > 0) {
        w->extra = (uint8_t *)win_alloc((size_t)w->cb_extra);
        if (!w->extra) {
            win_handle_free(h);
            win_free(w);
            return 0;
        }
    }
    wrgn_init(&w->update);
    w->vs.max = w->hs.max = 100;

    if (!(style & (WS_CHILD | WS_POPUP))) {
        style |= WS_CAPTION | WS_CLIPSIBLINGS;    /* overlapped windows */
        w->need_size = 1;
    }
    DWORD want_vis = style & WS_VISIBLE;
    w->style = style & ~WS_VISIBLE;

    /* default size and position for overlapped windows */
    RECT area;
    user_work_area(&area);
    int sw = area.right - area.left, sh = area.bottom - area.top;
    if (x == CW_USEDEFAULT) {
        x = area.left + 16 + (cascade % 8) * 22;
        y = area.top + 16 + (cascade % 8) * 22;
        cascade++;
    }
    if (cx == CW_USEDEFAULT) {
        cx = sw * 3 / 4;
        cy = sh * 3 / 4;
    }
    RECT rc = { x, y, x + cx, y + cy };
    if (parent != U.desktop)
        OffsetRect(&rc, parent->client.left, parent->client.top);
    w->rc = rc;
    nc_calc(w->style, w->exstyle, user_menu_bar_height(w), own_icon(w), &w->rc, &w->client);
    w->text = win_strdup(title ? title : "");
    if (!w->text) {
        wrgn_free(&w->update);
        win_free(w->extra);
        win_handle_free(h);
        win_free(w);
        return 0;
    }

    if (parent && (style & WS_CHILD))
        link_bottom(w);
    else
        link_top(w);
    /* its normal place is the one asked for, minimized or not; one made
     * minimized but hidden (WinMine's, then shown SW_SHOWNORMAL) is an icon
     * already, as in Windows (a visible one becomes one in ShowWindow) */
    SetRect(&w->normal, x, y, x + cx, y + cy);
    if ((w->style & WS_MINIMIZE) && !want_vis) {
        RECT r;
        user_icon_slot(w, &r);
        if (parent != U.desktop)
            OffsetRect(&r, parent->client.left, parent->client.top);
        w->rc = r;
        nc_calc(w->style, w->exstyle, user_menu_bar_height(w), own_icon(w), &w->rc, &w->client);
    }

    CREATESTRUCT cs = { param, inst, menu, hparent, cy, cx, y, x, (LONG)style, title, klass, ex };
    /* HCBT_CREATEWND: the window there, before its first message (MFC's
     * hook takes the window for its object then, subclasses it); its
     * place and size as worked out already */
    CBT_CREATEWND cbt = { &cs, 0 };
    if (user_hook(WH_CBT, HCBT_CREATEWND, (WPARAM)h, (LPARAM)(intptr_t)&cbt)) {
        destroy_window(h);
        return 0;
    }
    if (!IsWindow(h))
        return 0;
    if (!SendMessage(h, WM_NCCREATE, 0, (LPARAM)(intptr_t)&cs)) {
        destroy_window(h);
        return 0;
    }
    if (SendMessage(h, WM_CREATE, 0, (LPARAM)(intptr_t)&cs) == -1) {
        destroy_window(h);
        return 0;
    }
    if (!IsWindow(h))
        return 0;
    if (!w->need_size) {                /* child and pop-up windows: now */
        RECT cl = w->client;
        rect_to_parent(w, &cl);
        SendMessage(h, WM_SIZE, SIZE_RESTORED, MAKELPARAM(cl.right - cl.left, cl.bottom - cl.top));
        SendMessage(h, WM_MOVE, 0, MAKELPARAM(cl.left, cl.top));
    }
    if ((style & WS_CHILD) && !(ex & WS_EX_NOPARENTNOTIFY))
        SendMessage(parent->h, WM_PARENTNOTIFY, WM_CREATE, MAKELPARAM(h, w->id));
    if (!IsWindow(h))
        return 0;
    if (want_vis) {
        int cmd = (style & WS_MAXIMIZE) ? SW_SHOWMAXIMIZED :
                  (style & WS_MINIMIZE) ? SW_SHOWMINIMIZED : SW_SHOW;
        w->style &= ~(WS_MAXIMIZE | WS_MINIMIZE);
        ShowWindow(h, cmd);
    }
    /* the shell's hook: a top-level window of a program's there */
    if (!(style & WS_CHILD) && !w->owner && IsWindow(h))
        user_hook(WH_SHELL, HSHELL_WINDOWCREATED, (WPARAM)h, 0);
    return h;
}

HWND WINAPI CreateWindow(LPCSTR klass, LPCSTR title, DWORD style, int x, int y, int cx, int cy,
                         HWND parent, HMENU menu, HINSTANCE inst, LPVOID param)
{
    return CreateWindowEx(0, klass, title, style, x, y, cx, cy, parent, menu, inst, param);
}

static void send_destroy(wwnd *w)
{
    w->destroying = 1;
    SendMessage(w->h, WM_DESTROY, 0, 0);
    for (wwnd *c = w->child; c; c = c->next)
        send_destroy(c);
}

static void free_tree(wwnd *w)
{
    /* the children first, their parent still theirs (GetParent at their
     * WM_NCDESTROY, as in Windows: Word for Windows 1.0's subclassed
     * controls find their data through it) */
    while (w->child) {
        wwnd *c = w->child;
        w->child = c->next;
        free_tree(c);
    }
    HWND h = w->h;
    SendMessage(h, WM_NCDESTROY, 0, 0);
    if (U.focus == w) U.focus = NULL;
    if (U.active == w) U.active = NULL;
    if (U.capture == w) U.capture = NULL;
    if (U.locked == w) U.locked = NULL;
    user_caret_window_gone(h);
    user_shell_window_gone(h);
    user_hotkey_window_gone(h);
    user_kill_window_timers(h);
    user_purge_window(h);
    while (w->props) {
        wprop *p = w->props;
        w->props = p->next;
        DeleteAtom(p->atom);
        win_free(p);
    }
    user_menu_destroy_window(w);
    if (w->owndc)
        DeleteDC(w->owndc);
    wrgn_free(&w->update);
    win_free(w->text);
    win_free(w->extra);
    win_handle_free(h);
    win_free(w);
}

/* the CBT hook may keep it; the shell's hears of a top-level one going */
BOOL WINAPI DestroyWindow(HWND h)
{
    wwnd *w = (wwnd *)win_handle_get(h, WOBJ_WINDOW);
    if (!w || w == U.desktop || w->destroying)
        return FALSE;
    if (user_hook(WH_CBT, HCBT_DESTROYWND, (WPARAM)h, 0))
        return FALSE;
    w = (wwnd *)win_handle_get(h, WOBJ_WINDOW);
    if (!w || w->destroying)
        return FALSE;
    if (!(w->style & WS_CHILD) && !w->owner)
        user_hook(WH_SHELL, HSHELL_WINDOWDESTROYED, (WPARAM)h, 0);
    return destroy_window(h);
}

static BOOL destroy_window(HWND h)
{
    wwnd *w = (wwnd *)win_handle_get(h, WOBJ_WINDOW);
    if (!w || w == U.desktop || w->destroying)
        return FALSE;

    /* Preserve the hourglass during the potentially slow WM_DESTROY and
     * resource release of a top-level application window. Normal dialogs
     * and transient child controls must not flash the wait cursor. */
    int wait_close = !(w->style & WS_CHILD) && !w->owner && !w->dialog && w->task;
    if (wait_close)
        cursor_wait_begin();

    /* owned popups go first */
    if (!(w->style & WS_CHILD))
        for (wwnd *t = U.desktop->child, *n; t; t = n) {
            n = t->next;
            if (t->owner == w) {
                DestroyWindow(t->h);
                n = U.desktop->child;          /* list changed */
            }
        }

    int was_active = U.active == w;
    if (w->style & WS_VISIBLE)
        SetWindowPos(h, 0, 0, 0, 0, 0, SWP_HIDEWINDOW | SWP_NOMOVE | SWP_NOSIZE |
                     SWP_NOZORDER | SWP_NOACTIVATE);
    if (U.focus && (U.focus == w || IsChild(h, U.focus->h)))
        U.focus = NULL;
    if ((w->style & WS_CHILD) && !(w->exstyle & WS_EX_NOPARENTNOTIFY) && w->parent)
        SendMessage(w->parent->h, WM_PARENTNOTIFY, WM_DESTROY, MAKELPARAM(h, w->id));

    send_destroy(w);
    unlink_wnd(w);
    free_tree(w);
    if (was_active)
        activate_other(NULL);
    if (wait_close)
        cursor_wait_end();
    return TRUE;
}

/* ---------------------------------------------------------------- long / word / text */

LONG WINAPI GetWindowLong(HWND h, int index)
{
    wwnd *w = user_wnd(h);
    if (!w)
        return 0;
    switch (index) {
    case GWL_WNDPROC: return (LONG)(intptr_t)w->proc;
    case GWL_STYLE: return (LONG)w->style;
    case GWL_EXSTYLE: return (LONG)w->exstyle;
    default:
        if (index >= 0 && index + 4 <= w->cb_extra) {
            LONG v;
            memcpy(&v, w->extra + index, 4);
            return v;
        }
        return 0;
    }
}

LONG WINAPI SetWindowLong(HWND h, int index, LONG value)
{
    wwnd *w = user_wnd(h);
    if (!w)
        return 0;
    LONG old = GetWindowLong(h, index);
    switch (index) {
    case GWL_WNDPROC: w->proc = (WNDPROC)(intptr_t)value; break;
    case GWL_STYLE: w->style = (DWORD)value; win_sys.vis_gen++; break;
    case GWL_EXSTYLE: w->exstyle = (DWORD)value; break;
    default:
        if (index >= 0 && index + 4 <= w->cb_extra)
            memcpy(w->extra + index, &value, 4);
        break;
    }
    return old;
}

WORD WINAPI GetWindowWord(HWND h, int index)
{
    wwnd *w = user_wnd(h);
    if (!w)
        return 0;
    switch (index) {
    case GWW_ID: return (WORD)w->id;
    case GWW_HINSTANCE: return w->inst;
    case GWW_HWNDPARENT: return GetParent(h);
    default:
        if (index >= 0 && index + 2 <= w->cb_extra) {
            WORD v;
            memcpy(&v, w->extra + index, 2);
            return v;
        }
        return 0;
    }
}

WORD WINAPI SetWindowWord(HWND h, int index, WORD value)
{
    wwnd *w = user_wnd(h);
    if (!w)
        return 0;
    WORD old = GetWindowWord(h, index);
    switch (index) {
    case GWW_ID: w->id = value; break;
    case GWW_HINSTANCE: w->inst = value; break;
    default:
        if (index >= 0 && index + 2 <= w->cb_extra)
            memcpy(w->extra + index, &value, 2);
        break;
    }
    return old;
}

int WINAPI GetDlgCtrlID(HWND h) { wwnd *w = user_wnd(h); return w ? (int)w->id : 0; }

/* Another program's window (not a control): its title as it is kept, no
 * message, as Windows 95 does. The taskbar asks for it when the window has
 * just been made, and its procedure may not be ready (Delphi's programs) */
static const wwnd *others_window(HWND h)
{
    const wwnd *w = user_wnd(h);
    return w && !(w->style & WS_CHILD) && w->task != GetCurrentTask() ? w : NULL;
}

int WINAPI GetWindowText(HWND h, LPSTR buf, int max)
{
    if (!buf || max <= 0)
        return 0;
    buf[0] = 0;
    const wwnd *w = others_window(h);
    if (w) {
        lstrcpyn(buf, w->text ? w->text : "", max);
        return lstrlen(buf);
    }
    return (int)SendMessage(h, WM_GETTEXT, (WPARAM)max, (LPARAM)(intptr_t)buf);
}

int WINAPI GetWindowTextLength(HWND h)
{
    const wwnd *w = others_window(h);
    if (w)
        return w->text ? lstrlen(w->text) : 0;
    return (int)SendMessage(h, WM_GETTEXTLENGTH, 0, 0);
}

void WINAPI SetWindowText(HWND h, LPCSTR text)
{
    SendMessage(h, WM_SETTEXT, 0, (LPARAM)(intptr_t)(text ? text : ""));
}

/* ---------------------------------------------------------------- properties */

/* each property to proc: its name (a string's, or an atom's number), its
 * data; what proc returned last (it stops at 0), -1 if none */
int WINAPI EnumProps(HWND h, PROPENUMPROC proc)
{
    wwnd *w = user_wnd(h);
    int r = -1;
    for (wprop *p = w ? w->props : NULL, *n; p && proc; p = n) {
        n = p->next;                    /* the procedure may remove it */
        char name[64];
        LPCSTR s = p->atom >= 0xC000 && GetAtomName(p->atom, name, sizeof(name)) ? name
                   : MAKEINTATOM(p->atom);
        r = proc(h, s, p->data);
        if (!r)
            break;
    }
    return r;
}

BOOL WINAPI SetProp(HWND h, LPCSTR name, HANDLE data)
{
    wwnd *w = user_wnd(h);
    if (!w)
        return FALSE;
    ATOM a = IS_INTRESOURCE(name) ? (ATOM)(uintptr_t)name : AddAtom(name);
    for (wprop *p = w->props; p; p = p->next)
        if (p->atom == a) {
            p->data = data;
            if (!IS_INTRESOURCE(name))
                DeleteAtom(a);
            return TRUE;
        }
    wprop *p = (wprop *)win_alloc(sizeof(*p));
    if (!p)
        return FALSE;
    p->atom = a;
    if (IS_INTRESOURCE(name))
        win_atom_keep(a);               /* RemoveProp takes one off (Delphi's programs */
    p->data = data;                     /* set all theirs by the atom) */
    p->next = w->props;
    w->props = p;
    return TRUE;
}

static wprop **find_prop(wwnd *w, LPCSTR name)
{
    ATOM a = IS_INTRESOURCE(name) ? (ATOM)(uintptr_t)name : FindAtom(name);
    if (!a)
        return NULL;
    for (wprop **pp = &w->props; *pp; pp = &(*pp)->next)
        if ((*pp)->atom == a)
            return pp;
    return NULL;
}

HANDLE WINAPI GetProp(HWND h, LPCSTR name)
{
    wwnd *w = user_wnd(h);
    wprop **pp = w ? find_prop(w, name) : NULL;
    return pp ? (*pp)->data : 0;
}

HANDLE WINAPI RemoveProp(HWND h, LPCSTR name)
{
    wwnd *w = user_wnd(h);
    wprop **pp = w ? find_prop(w, name) : NULL;
    if (!pp)
        return 0;
    wprop *p = *pp;
    HANDLE d = p->data;
    *pp = p->next;
    DeleteAtom(p->atom);
    win_free(p);
    return d;
}

/* ---------------------------------------------------------------- desktop */

void user_init_windows(void)
{
    gdi_overlay_hook = user_overlay_icons;
    user_register_builtin("#32769", user_desktop_proc, CS_DBLCLKS, 0, 0, 0);
    wclass *c = user_find_class("#32769");
    wwnd *d = (wwnd *)win_alloc(sizeof(*d));
    d->h = win_handle_alloc(WOBJ_WINDOW, d);
    d->cls = c;
    d->proc = c->wc.lpfnWndProc;
    d->style = WS_VISIBLE | WS_CLIPCHILDREN | WS_POPUP;
    SetRect(&d->rc, 0, 0, win_sys.screen.width, win_sys.screen.height);
    d->client = d->rc;
    d->text = win_strdup("");
    wrgn_init(&d->update);
    U.desktop = d;
    wrgn r;
    wrgn_init(&r);
    wrgn_set_rect(&r, &d->rc);
    add_update(d, &r, 1);
    wrgn_free(&r);
}

/* the mouse, its left button down at pt (screen), moved far enough to be
 * dragging before it went up (or a key was pressed) */
BOOL WINAPI DragDetect(HWND h, POINT pt)
{
    int dx = GetSystemMetrics(SM_CXDOUBLECLK) / 2, dy = GetSystemMetrics(SM_CYDOUBLECLK) / 2;
    BOOL drag = FALSE;
    if (!user_wnd(h))
        return FALSE;
    if (dx < 2) dx = 2;
    if (dy < 2) dy = 2;
    SetCapture(h);
    for (;;) {
        MSG m;
        if (!user_peek(&m, 0, 0, 0, PM_REMOVE)) {
            if (win_sys.input)
                win_sys.input->idle();
            continue;
        }
        if (m.message == WM_QUIT) {
            PostQuitMessage((int)m.wParam);
            break;
        }
        if (m.message == WM_LBUTTONUP || m.message == WM_KEYDOWN ||
            m.message == WM_RBUTTONDOWN)
            break;
        if (m.message == WM_MOUSEMOVE &&
            (abs(U.mouse_x - pt.x) > dx || abs(U.mouse_y - pt.y) > dy)) {
            drag = TRUE;
            break;
        }
    }
    ReleaseCapture();
    return drag;
}

/* ---------------------------------------------------------------- Windows 3.1's own */

/* the OEM layer (the display, the keyboard, the mouse) is always on;
 * installable drivers are the programs' (their DLLs go with them) */
void WINAPI EnableOEMLayer(void) {}
void WINAPI DisableOEMLayer(void) {}
void WINAPI UnloadInstalledDrivers(void) {}

DWORD WINAPI IconSize(void)
{
    return MAKELONG(GetSystemMetrics(SM_CXICON), GetSystemMetrics(SM_CYICON));
}

/* a task locked as the only one taking input: not with WINN's tasks */
int WINAPI LockMyTask(BOOL lock) { (void)lock; return 0; }

/* the next (previous) visible top-level window of the window's task, after
 * it in the order of the windows, around; 0 if it is the only one */
HWND WINAPI GetNextQueueWindow(HWND h, BOOL previous)
{
    wwnd *w = user_wnd(h);
    while (w && w->parent && w->parent != U.desktop)
        w = w->parent;
    if (!w || !w->parent)
        return 0;
    HTASK task = w->task;
    HWND start = w->h, cur = start;
    for (;;) {
        HWND next = GetWindow(cur, previous ? GW_HWNDPREV : GW_HWNDNEXT);
        if (!next)
            next = GetWindow(cur, previous ? GW_HWNDLAST : GW_HWNDFIRST);
        if (!next || next == start)
            return 0;
        if (GetWindowTask(next) == task && IsWindowVisible(next))
            return next;
        cur = next;
    }
}

/* the child at a point of the parent's client area, those of the kinds
 * not asked for passed over; the parent itself if none, 0 if the point is
 * outside it */
HWND WINAPI ChildWindowFromPointEx(HWND hp, POINT pt, UINT flags)
{
    wwnd *p = user_wnd(hp);
    if (!p)
        return 0;
    POINT s = { pt.x + p->client.left, pt.y + p->client.top };
    if (!PtInRect(&p->rc, s))
        return 0;
    for (wwnd *c = p->child; c; c = c->next) {
        if (((flags & CWP_SKIPINVISIBLE) && !(c->style & WS_VISIBLE)) ||
            ((flags & CWP_SKIPDISABLED) && (c->style & WS_DISABLED)) ||
            ((flags & CWP_SKIPTRANSPARENT) && (c->exstyle & WS_EX_TRANSPARENT)))
            continue;
        if (PtInRect(&c->rc, s))
            return c->h;
    }
    return hp;
}

/* a property of 32 bits: its low word the name's, its high word a second
 * property's (the name and \001, or #\001 and the atom) */
static LPCSTR high_name(LPCSTR name, char buf[40])
{
    if (!((uintptr_t)name >> 16))
        wsprintf(buf, "#\001%u", (UINT)(uintptr_t)name);
    else
    {
        lstrcpyn(buf, name, 37);
        lstrcat(buf, "\001");
    }
    return buf;
}

BOOL WINAPI SetPropEx(HWND h, LPCSTR name, DWORD data)
{
    char hi[40];
    return SetProp(h, name, (HANDLE)LOWORD(data)) &&
           SetProp(h, high_name(name, hi), (HANDLE)HIWORD(data));
}

DWORD WINAPI GetPropEx(HWND h, LPCSTR name)
{
    char hi[40];
    return MAKELONG((WORD)(uintptr_t)GetProp(h, name),
                    (WORD)(uintptr_t)GetProp(h, high_name(name, hi)));
}

DWORD WINAPI RemovePropEx(HWND h, LPCSTR name)
{
    char hi[40];
    return MAKELONG((WORD)(uintptr_t)RemoveProp(h, name),
                    (WORD)(uintptr_t)RemoveProp(h, high_name(name, hi)));
}

/* a window's help context (Windows 95 keeps it as the property "SysCH") */
BOOL WINAPI SetWindowContextHelpID(HWND h, DWORD id) { return SetPropEx(h, "SysCH", id); }
DWORD WINAPI GetWindowContextHelpID(HWND h) { return GetPropEx(h, "SysCH"); }
