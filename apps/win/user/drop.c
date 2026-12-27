/*
 * drop.c - files dropped on windows: WM_DROPFILES to one that asked for
 * them (DragAcceptFiles, WS_EX_ACCEPTFILES), by the shell that has them
 * dragged (DropTargetN, DropFilesN).
 *
 * An HDROP is WINN's own, the same for a native program, one of Windows
 * 3.1 and one of Windows 95: what it has the program asks with
 * DragQueryFile and DragQueryPoint. DragFinish frees it, else the end of
 * the window's task.
 *
 * Copyright (c) 2026 murm386 contributors. MIT License.
 */
#include <string.h>
#include "user.h"

typedef struct drop {
    struct drop *next;
    HDROP h;
    HTASK task;                     /* the window's it was dropped on */
    POINT pt;                       /* in its client area */
    int   nc;                       /* not there, but on its frame */
    char  files[1];                 /* each with its NUL, one more at the end */
} drop;
static drop *drops;

void WINAPI DragAcceptFiles(HWND h, BOOL accept)
{
    wwnd *w = user_wnd(h);
    if (!w)
        return;
    if (accept)
        w->exstyle |= WS_EX_ACCEPTFILES;
    else
        w->exstyle &= ~WS_EX_ACCEPTFILES;
}

/* the window at the point, or the nearest one it is in that takes files */
HWND WINAPI DropTargetN(int x, int y)
{
    POINT p = { x, y };
    for (wwnd *w = user_wnd(WindowFromPoint(p)); w && w != U.desktop; w = w->parent) {
        if (w->style & WS_DISABLED)
            return 0;
        if (w->exstyle & WS_EX_ACCEPTFILES)
            return w->h;
    }
    return 0;
}

BOOL WINAPI DropFilesN(HWND h, int x, int y, LPCSTR files)
{
    size_t n = 0;
    RECT rc;
    if (!files || !files[0] || !IsWindow(h))
        return FALSE;
    while (files[n])
        n += strlen(files + n) + 1;
    drop *d = (drop *)win_alloc(sizeof(*d) + n);
    if (!d)
        return FALSE;
    d->h = win_handle_alloc(WOBJ_DROP, d);
    if (!d->h) {
        win_free(d);
        return FALSE;
    }
    d->task = GetWindowTask(h);
    d->pt.x = x;
    d->pt.y = y;
    ScreenToClient(h, &d->pt);
    GetClientRect(h, &rc);
    d->nc = !PtInRect(&rc, d->pt);
    memcpy(d->files, files, n + 1);
    d->next = drops;
    drops = d;
    if (PostMessage(h, WM_DROPFILES, d->h, 0))
        return TRUE;
    DragFinish(d->h);
    return FALSE;
}

/* the i-th name (-1: how many there are): its length; into buf, if there is one */
UINT WINAPI DragQueryFile(HDROP h, UINT i, LPSTR buf, UINT size)
{
    const drop *d = (const drop *)win_handle_get(h, WOBJ_DROP);
    const char *p = d ? d->files : "";
    UINT n = 0;
    if ((WORD)i == 0xFFFF) {
        for (; *p; p += strlen(p) + 1)
            n++;
        return n;
    }
    while (*p && i-- > 0)
        p += strlen(p) + 1;
    n = (UINT)strlen(p);
    if (n && buf && size) {
        lstrcpyn(buf, p, (int)size);
        n = (UINT)strlen(buf);
    }
    return n;
}

BOOL WINAPI DragQueryPoint(HDROP h, POINT *p)
{
    const drop *d = (const drop *)win_handle_get(h, WOBJ_DROP);
    if (!d || !p)
        return FALSE;
    *p = d->pt;
    return !d->nc;
}

void WINAPI DragFinish(HDROP h)
{
    for (drop **at = &drops; *at; at = &(*at)->next)
        if ((*at)->h == h) {
            drop *d = *at;
            *at = d->next;
            win_handle_free(h);
            win_free(d);
            return;
        }
}

void user_drop_task_ended(HTASK task)
{
    for (drop *d = drops, *next; d; d = next) {
        next = d->next;
        if (d->task == task)
            DragFinish(d->h);
    }
}
