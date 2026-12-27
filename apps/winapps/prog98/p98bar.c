/*
 * p98bar.c - PROG98's taskbar, at the foot of the screen: the Start button
 * (p98menu.c), a button for every top-level window, and at the right the
 * programs' icons (Shell_NotifyIcon), the keyboard's layout and the clock.
 *
 * WINN tells it of the windows (RegisterShellHookWindow) and of the icons
 * ("TrayNotify"); Ctrl+Esc and the Windows key come as SC_TASKLIST, as to
 * Windows' own. It never is the active window: a click on it leaves the
 * window it was in active.
 *
 * Copyright (c) 2026 murm386 contributors. MIT License.
 */
#include <string.h>
#include "windows.h"
#include "prog98.h"

#define BAR_H       28
#define SLIVER      2               /* what is seen of a hidden one */
#define MAXTASKS    40
#define MAXTRAY     12
#define TICK        250             /* ms */

#define IDM_CASCADE  101
#define IDM_TILEH    102
#define IDM_TILEV    103
#define IDM_MINALL   104
#define IDM_TASKLIST 105
#define IDM_PROPS    106
#define IDM_CLOSE    107
#define IDM_DATETIME 108

/* the bar's parts: the windows' buttons from P_TASK, the icons from P_TRAY */
enum { P_NONE, P_START, P_LANG, P_CLOCK, P_TASK = 16, P_TRAY = P_TASK + MAXTASKS };

typedef struct {
    HWND h;
    int  flash;                     /* it wants attention: ticks of blinking left, 1 stays lit */
    int  icon;                      /* minimized */
    char text[64];
} task_button;

static task_button tasks[MAXTASKS];
static int   ntasks;
static HWND  active;
static int   ntray;
static RECT  tray_rc, start_rc;     /* the notification area, the Start button */
static int   clock_w, lang_w;
static char  clock_text[12];
static int   pressed;               /* the part the button went down on */
static int   pressed_in;            /* the mouse still over it */
static int   start_down;
static DWORD start_closed;          /* when a click had the Start menu go away */
static int   hidden;                /* AutoHide: only a sliver of it */
static int   covered;               /* a window has the whole screen */
static int   away;                  /* ticks since the mouse left it */
static HFONT bold;
static HBRUSH checks;               /* the active window's button's */
static UINT  msg_hook, msg_tray;

/* the box of the text beside the mouse */
static HWND  tip;
static int   tip_part, tip_ticks;
static char  tip_text[80];

/* ---------------------------------------------------------------- places */

static void part_rect(int part, RECT *r)
{
    int t = 4, b = BAR_H - 2;
    SetRectEmpty(r);
    if (part == P_START) {
        *r = start_rc;
    } else if (part == P_CLOCK && p98.clock) {
        SetRect(r, tray_rc.right - clock_w, t, tray_rc.right, b);
    } else if (part == P_LANG) {
        int x = tray_rc.right - (p98.clock ? clock_w : 2) - lang_w;
        SetRect(r, x, t, x + lang_w, b);
    } else if (part >= P_TRAY && part < P_TRAY + ntray) {
        int x = tray_rc.left + 4 + (part - P_TRAY) * 18;
        SetRect(r, x, t, x + 18, b);
    } else if (part >= P_TASK && part < P_TASK + ntasks) {
        int left = start_rc.right + 5, room = tray_rc.left - 4 - left;
        int w = min(room / max(ntasks, 1), 160);
        int x = left + (part - P_TASK) * w;
        if (w > 6)
            SetRect(r, x, t, x + w - 3, b);
    }
}

static int part_at(int x, int y)
{
    POINT p = { x, y };
    RECT r;
    if (x <= start_rc.right && x >= 0 && y >= 0)    /* to the screen's corner */
        return P_START;
    for (int i = 0; i < ntasks; i++) {
        part_rect(P_TASK + i, &r);
        r.bottom = BAR_H;
        if (PtInRect(&r, p))
            return P_TASK + i;
    }
    for (int i = 0; i < ntray; i++) {
        part_rect(P_TRAY + i, &r);
        if (PtInRect(&r, p))
            return P_TRAY + i;
    }
    part_rect(P_LANG, &r);
    if (PtInRect(&r, p))
        return P_LANG;
    part_rect(P_CLOCK, &r);
    if (PtInRect(&r, p))
        return P_CLOCK;
    return P_NONE;
}

static void redraw_part(int part)
{
    RECT r;
    part_rect(part, &r);
    if (!IsRectEmpty(&r))
        InvalidateRect(p98.bar, &r, FALSE);
}

static void layout(void)
{
    RECT rc, was = tray_rc;
    NOTIFYICONDATA nid;
    HDC dc = GetDC(p98.bar);
    HGDIOBJ font = SelectObject(dc, GetStockObject(ANSI_VAR_FONT));
    GetClientRect(p98.bar, &rc);
    clock_w = LOWORD(GetTextExtent(dc, "00:00", 5)) + 12;
    lang_w = LOWORD(GetTextExtent(dc, "EN", 2)) + 8;
    SelectObject(dc, bold);
    SetRect(&start_rc, 2, 4, 2 + 26 + LOWORD(GetTextExtent(dc, "Start", 5)) + 6, BAR_H - 2);
    SelectObject(dc, font);
    ReleaseDC(p98.bar, dc);
    for (ntray = 0; ntray < MAXTRAY && GetTrayIconN(ntray, &nid);)
        ntray++;
    int w = 4 + ntray * 18 + lang_w + (p98.clock ? clock_w : 2);
    SetRect(&tray_rc, rc.right - 2 - w, 4, rc.right - 2, BAR_H - 2);
    if (!EqualRect(&was, &tray_rc))
        InvalidateRect(p98.bar, NULL, FALSE);
    else
        InvalidateRect(p98.bar, &tray_rc, FALSE);
}

/* ---------------------------------------------------------------- the windows */

static int is_task(HWND h)
{
    LONG ex = GetWindowLong(h, GWL_EXSTYLE);
    if (h == p98.bar || h == p98.desk || h == tip || !IsWindowVisible(h))
        return 0;
    return (ex & WS_EX_APPWINDOW) ||
           (!GetWindow(h, GW_OWNER) && !(ex & (WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE)));
}

/* the active window's button, a dialog's its owner's */
static int active_task(void)
{
    for (HWND h = active; h; h = GetWindow(h, GW_OWNER))
        for (int i = 0; i < ntasks; i++)
            if (tasks[i].h == h)
                return i;
    return -1;
}

static HWND seen[MAXTASKS];
static int  nseen;

static BOOL CALLBACK see(HWND h, LPARAM lp)
{
    (void)lp;
    if (nseen < MAXTASKS && is_task(h))
        seen[nseen++] = h;
    return TRUE;
}

/* a window that has all of the screen, not the desktop: a game, a slide
 * show. The taskbar is not over it */
static int covers_screen(HWND h)
{
    RECT r;
    if (!h || h == p98.desk || h == p98.bar || !IsWindow(h) || IsIconic(h) ||
        (GetWindowLong(h, GWL_STYLE) & WS_CAPTION) == WS_CAPTION)
        return 0;
    GetWindowRect(h, &r);
    return r.left <= 0 && r.top <= 0 && r.right >= GetSystemMetrics(SM_CXSCREEN) &&
           r.bottom >= GetSystemMetrics(SM_CYSCREEN);
}

/* the buttons as the windows are: the old ones keep their places */
static void sync_tasks(void)
{
    int was = ntasks, changed = 0, k;
    HWND a = GetActiveWindow();
    nseen = 0;
    EnumWindows(see, 0);
    for (int i = 0; i < ntasks; i++) {
        for (k = 0; k < nseen && seen[k] != tasks[i].h; k++)
            ;
        if (k < nseen) {
            seen[k] = 0;
            continue;
        }
        memmove(&tasks[i], &tasks[i + 1], sizeof(tasks[0]) * (size_t)(ntasks - i - 1));
        ntasks--;
        i--;
        changed = 1;
    }
    for (k = nseen - 1; k >= 0; k--)    /* the lowest one is the oldest */
        if (seen[k] && ntasks < MAXTASKS) {
            memset(&tasks[ntasks], 0, sizeof(tasks[0]));
            tasks[ntasks++].h = seen[k];
            changed = 1;
        }
    if (a != active) {
        int old = active_task();
        active = a;
        int now = active_task();
        if (old != now) {
            redraw_part(P_TASK + max(old, 0));
            redraw_part(P_TASK + max(now, 0));
        }
        if (now >= 0)
            tasks[now].flash = 0;
    }
    for (int i = 0; i < ntasks; i++) {
        char t[64];
        const int icon = IsIconic(tasks[i].h) != 0;
        GetWindowText(tasks[i].h, t, sizeof(t));
        if (icon != tasks[i].icon || strcmp(t, tasks[i].text)) {
            tasks[i].icon = icon;
            lstrcpy(tasks[i].text, t);
            if (!changed)
                redraw_part(P_TASK + i);
        }
    }
    if (changed || was != ntasks) {
        RECT r;
        GetClientRect(p98.bar, &r);
        r.left = start_rc.right;
        r.right = tray_rc.left;
        InvalidateRect(p98.bar, &r, FALSE);
        pressed = 0;
    }
    int cover = covers_screen(active);
    if (cover != covered) {
        covered = cover;
        ShowWindow(p98.bar, cover ? SW_HIDE : SW_SHOWNOACTIVATE);
    }
}

/* a window held by a modal dialog: the dialog comes forward instead */
static HWND enabled_popup(HWND h)
{
    if (IsWindowEnabled(h))
        return h;
    for (HWND t = GetWindow(GetDesktopWindow(), GW_CHILD); t; t = GetWindow(t, GW_HWNDNEXT))
        if (GetWindow(t, GW_OWNER) == h && IsWindowVisible(t))
            return enabled_popup(t);
    return h;
}

static void switch_to(HWND h)
{
    if (IsIconic(h))
        PostMessage(h, WM_SYSCOMMAND, SC_RESTORE, 0);
    BringWindowToTop(h);
    SetActiveWindow(enabled_popup(h));
}

static void task_click(int i)
{
    HWND h = tasks[i].h;
    tasks[i].flash = 0;
    if (i == active_task() && !IsIconic(h)) {
        if ((GetWindowLong(h, GWL_STYLE) & WS_MINIMIZEBOX) && IsWindowEnabled(h))
            PostMessage(h, WM_SYSCOMMAND, SC_MINIMIZE, 0);
    } else {
        switch_to(h);
    }
    sync_tasks();
}

void p98_minimize_all(void)
{
    for (int i = 0; i < ntasks; i++)
        if (!IsIconic(tasks[i].h) && IsWindowEnabled(tasks[i].h) &&
            (GetWindowLong(tasks[i].h, GWL_STYLE) & WS_MINIMIZEBOX))
            PostMessage(tasks[i].h, WM_SYSCOMMAND, SC_MINIMIZE, 0);
}

static void arrange(UINT how, int cascade)
{
    HWND list[MAXTASKS];
    UINT n = 0;
    nseen = 0;
    EnumWindows(see, 0);                /* from the top one */
    for (int i = 0; i < nseen; i++) {
        HWND h = seen[i];
        if (IsIconic(h) || (GetWindowLong(h, GWL_STYLE) & WS_CAPTION) != WS_CAPTION)
            continue;
        if (IsZoomed(h))
            ShowWindow(h, SW_RESTORE);
        list[n++] = h;
    }
    if (n) {
        TileWindowsN(0, how, NULL, n, list, cascade);
        SetActiveWindow(list[0]);
    }
}

/* ---------------------------------------------------------------- drawing */

static void draw_task(HDC dc, int i)
{
    RECT r;
    task_button *t = &tasks[i];
    int on = i == active_task() && !IsIconic(t->h), down = on || (pressed == P_TASK + i && pressed_in);
    int lit = t->flash & 1;
    part_rect(P_TASK + i, &r);
    if (IsRectEmpty(&r))
        return;
    DrawEdge(dc, &r, down ? EDGE_SUNKEN : EDGE_RAISED, BF_RECT | BF_SOFT | BF_ADJUST);
    if (lit && !on) {
        FillRect(dc, &r, (HBRUSH)(COLOR_HIGHLIGHT + 1));
    } else if (on && checks) {
        SetTextColor(dc, GetSysColor(COLOR_BTNHIGHLIGHT));
        SetBkColor(dc, GetSysColor(COLOR_BTNFACE));
        FillRect(dc, &r, checks);
    } else {
        FillRect(dc, &r, (HBRUSH)(COLOR_BTNFACE + 1));
    }
    if (down)
        OffsetRect(&r, 1, 1);
    int x = r.left + 2;
    HICON icon = GetWindowIconN(t->h, FALSE);
    if (r.right - x >= 16) {
        DrawIconEx(dc, x, (r.top + r.bottom - 16) / 2, icon ? icon : LoadIcon(0, IDI_APPLICATION),
                   16, 16, 0, 0, DI_NORMAL);
        x += 19;
    }
    r.left = x;
    if (r.right - r.left < 8)
        return;
    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, GetSysColor(lit && !on ? COLOR_HIGHLIGHTTEXT : COLOR_BTNTEXT));
    SelectObject(dc, on ? bold : GetStockObject(ANSI_VAR_FONT));
    DrawText(dc, t->text, -1, &r, DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX | DT_END_ELLIPSIS);
}

static void draw_start(HDC dc)
{
    RECT r = start_rc;
    int down = start_down;
    DrawEdge(dc, &r, down ? EDGE_SUNKEN : EDGE_RAISED, BF_RECT | BF_SOFT | BF_ADJUST);
    FillRect(dc, &r, (HBRUSH)(COLOR_BTNFACE + 1));
    if (down)
        OffsetRect(&r, 1, 1);
    DrawIconEx(dc, r.left + 2, (r.top + r.bottom - 16) / 2, p98_own_icon(ICO_START), 16, 16, 0, 0, DI_NORMAL);
    r.left += 22;
    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, GetSysColor(COLOR_BTNTEXT));
    SelectObject(dc, bold);
    DrawText(dc, "Start", -1, &r, DT_SINGLELINE | DT_VCENTER);
}

static void draw_tray(HDC dc)
{
    RECT r = tray_rc, x;
    NOTIFYICONDATA nid;
    DrawEdge(dc, &r, BDR_SUNKENOUTER, BF_RECT | BF_ADJUST);
    FillRect(dc, &r, (HBRUSH)(COLOR_BTNFACE + 1));
    for (int i = 0; i < ntray && GetTrayIconN(i, &nid); i++) {
        part_rect(P_TRAY + i, &x);
        if (nid.hIcon)
            DrawIconEx(dc, x.left + 1, (x.top + x.bottom - 16) / 2, nid.hIcon, 16, 16, 0, 0, DI_NORMAL);
    }
    SelectObject(dc, GetStockObject(ANSI_VAR_FONT));
    SetBkMode(dc, TRANSPARENT);
    part_rect(P_LANG, &x);
    InflateRect(&x, -1, -3);
    FillRect(dc, &x, (HBRUSH)(COLOR_HIGHLIGHT + 1));
    SetTextColor(dc, GetSysColor(COLOR_HIGHLIGHTTEXT));
    DrawText(dc, GetKeyboardLayoutN() ? "RU" : "EN", -1, &x, DT_SINGLELINE | DT_CENTER | DT_VCENTER);
    if (p98.clock) {
        part_rect(P_CLOCK, &x);
        SetTextColor(dc, GetSysColor(COLOR_BTNTEXT));
        DrawText(dc, clock_text, -1, &x, DT_SINGLELINE | DT_CENTER | DT_VCENTER);
    }
}

static void paint(HWND h)
{
    PAINTSTRUCT ps;
    RECT rc, r, x;
    HDC dc = BeginPaint(h, &ps);
    HGDIOBJ font = SelectObject(dc, GetStockObject(ANSI_VAR_FONT));
    GetClientRect(h, &rc);
    /* the bar's face, but where a part draws itself all over: no flicker */
    SaveDC(dc);
    ExcludeClipRect(dc, start_rc.left, start_rc.top, start_rc.right, start_rc.bottom);
    ExcludeClipRect(dc, tray_rc.left, tray_rc.top, tray_rc.right, tray_rc.bottom);
    for (int i = 0; i < ntasks; i++) {
        part_rect(P_TASK + i, &r);
        if (!IsRectEmpty(&r))
            ExcludeClipRect(dc, r.left, r.top, r.right, r.bottom);
    }
    r = rc;
    FillRect(dc, &r, (HBRUSH)(COLOR_BTNFACE + 1));
    r.bottom = 2;
    DrawEdge(dc, &r, BDR_RAISEDOUTER | BDR_RAISEDINNER, BF_TOP);
    RestoreDC(dc, -1);
    if (IntersectRect(&x, &start_rc, &ps.rcPaint))
        draw_start(dc);
    for (int i = 0; i < ntasks; i++) {
        part_rect(P_TASK + i, &r);
        if (IntersectRect(&x, &r, &ps.rcPaint))
            draw_task(dc, i);
    }
    if (IntersectRect(&x, &tray_rc, &ps.rcPaint))
        draw_tray(dc);
    SelectObject(dc, font);
    EndPaint(h, &ps);
}

/* ---------------------------------------------------------------- the box with a part's text */

static LRESULT CALLBACK TipProc(HWND h, UINT msg, WPARAM wp, LPARAM lp)
{
    if (msg == WM_PAINT) {
        PAINTSTRUCT ps;
        RECT r;
        HDC dc = BeginPaint(h, &ps);
        GetClientRect(h, &r);
        FillRect(dc, &r, (HBRUSH)(COLOR_INFOBK + 1));
        SelectObject(dc, GetStockObject(ANSI_VAR_FONT));
        SetBkMode(dc, TRANSPARENT);
        SetTextColor(dc, GetSysColor(COLOR_INFOTEXT));
        DrawText(dc, tip_text, -1, &r, DT_SINGLELINE | DT_CENTER | DT_VCENTER | DT_NOPREFIX);
        EndPaint(h, &ps);
        return 0;
    }
    if (msg == WM_NCHITTEST)
        return HTTRANSPARENT;
    return DefWindowProc(h, msg, wp, lp);
}

static void tip_hide(void)
{
    if (tip && IsWindowVisible(tip))
        ShowWindow(tip, SW_HIDE);
    tip_part = P_NONE;
    tip_ticks = 0;
}

static int tip_of(int part, char *out, int size)
{
    static const char *const days[] = { "Sunday", "Monday", "Tuesday", "Wednesday", "Thursday", "Friday",
                                        "Saturday" };
    static const char *const months[] = { "January", "February", "March", "April", "May", "June", "July",
                                          "August", "September", "October", "November", "December" };
    out[0] = 0;
    if (part == P_START) {
        lstrcpyn(out, "Click here to begin", size);
    } else if (part == P_LANG) {
        lstrcpyn(out, GetKeyboardLayoutN() ? "Russian" : "English", size);
    } else if (part == P_CLOCK) {
        SYSTEMTIME_N t;
        GetLocalTimeN(&t);
        wsprintf(out, "%s, %s %d, %d", days[t.wDayOfWeek % 7], months[(t.wMonth + 11) % 12], t.wDay, t.wYear);
    } else if (part >= P_TRAY) {
        NOTIFYICONDATA nid;
        if (GetTrayIconN(part - P_TRAY, &nid) && (nid.uFlags & NIF_TIP))
            lstrcpyn(out, nid.szTip, size);
    } else if (part >= P_TASK && part < P_TASK + ntasks) {
        /* only a name the button has no room for */
        RECT r;
        HDC dc = GetDC(p98.bar);
        HGDIOBJ font = SelectObject(dc, part - P_TASK == active_task() ? bold : GetStockObject(ANSI_VAR_FONT));
        part_rect(part, &r);
        int w = LOWORD(GetTextExtent(dc, tasks[part - P_TASK].text, lstrlen(tasks[part - P_TASK].text)));
        SelectObject(dc, font);
        ReleaseDC(p98.bar, dc);
        if (w > r.right - r.left - 26)
            lstrcpyn(out, tasks[part - P_TASK].text, size);
    }
    return out[0] != 0;
}

static void tip_show(int part)
{
    RECT r, b;
    if (!tip_of(part, tip_text, sizeof(tip_text)))
        return;
    if (!tip)
        tip = CreateWindowEx(WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, "tooltips_class", "",
                             WS_POPUP | WS_BORDER, 0, 0, 10, 10, p98.bar, 0, p98.inst, NULL);
    if (!tip)
        return;
    HDC dc = GetDC(tip);
    HGDIOBJ font = SelectObject(dc, GetStockObject(ANSI_VAR_FONT));
    int w = LOWORD(GetTextExtent(dc, tip_text, lstrlen(tip_text))) + 8, h = p98.line_h + 5;
    SelectObject(dc, font);
    ReleaseDC(tip, dc);
    part_rect(part, &r);
    GetWindowRect(p98.bar, &b);
    int x = min(r.left, b.right - w - 2);
    SetWindowPos(tip, HWND_TOPMOST, max(x, 0), b.top - h - 1, w, h, SWP_NOACTIVATE | SWP_SHOWWINDOW);
    InvalidateRect(tip, NULL, FALSE);
    UpdateWindow(tip);
}

/* ---------------------------------------------------------------- where the bar is */

static void place(void)
{
    int sw = GetSystemMetrics(SM_CXSCREEN), sh = GetSystemMetrics(SM_CYSCREEN);
    RECT work = { 0, 0, sw, sh - BAR_H }, now;
    SystemParametersInfo(SPI_GETWORKAREA, 0, &now, 0);
    if (p98.auto_hide)
        work.bottom = sh;
    if (!EqualRect(&work, &now))
        SystemParametersInfo(SPI_SETWORKAREA, 0, p98.auto_hide ? NULL : &work, 0);
    SetWindowPos(p98.bar, p98.on_top || p98.auto_hide ? HWND_TOPMOST : HWND_NOTOPMOST, 0,
                 sh - (hidden ? SLIVER : BAR_H), sw, BAR_H, SWP_NOACTIVATE);
}

static void hide(int on)
{
    if (hidden == on)
        return;
    hidden = on;
    away = 0;
    tip_hide();
    place();
}

void p98_bar_settings(void)
{
    static int icon_there;
    if (!p98.auto_hide)
        hidden = 0;
    /* the volume's icon, where there is the sound's driver */
    OFSTRUCT of;
    char path[160];
    GetWindowsDirectory(path, 128);
    if (path[0] && path[lstrlen(path) - 1] != '\\')
        lstrcat(path, "\\");
    lstrcat(path, "SYSTEM\\MMSYSTEM.DLL");
    int want = p98.volume && OpenFile(path, &of, OF_EXIST) != HFILE_ERROR;
    if (want != icon_there) {
        NOTIFYICONDATA nid;
        memset(&nid, 0, sizeof(nid));
        nid.cbSize = sizeof(nid);
        nid.hWnd = p98.bar;
        nid.uID = 1;
        nid.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP;
        nid.uCallbackMessage = WM_P98_TRAY;
        nid.hIcon = p98_own_icon(ICO_VOLUME);
        lstrcpy(nid.szTip, "Volume");
        Shell_NotifyIcon(want ? NIM_ADD : NIM_DELETE, &nid);
        icon_there = want;
    }
    place();
    layout();
}

/* ---------------------------------------------------------------- Taskbar Properties */

#define IDC_ONTOP   100
#define IDC_HIDE    101
#define IDC_SMALL   102
#define IDC_CLOCK   103
#define IDC_VOLUME  104
#define IDC_CLEAR   105
#define IDC_GROUPS  106
#define IDC_APPLY   107

static const DLGTEMPLATE_N props_tpl = {
    WS_POPUP | WS_CAPTION | WS_SYSMENU | DS_MODALFRAME, 14, 40, 30, 214, 146, NULL, NULL,
    "Taskbar Properties", 8, "MS Sans Serif"
};
#define CHECK (BS_AUTOCHECKBOX | WS_TABSTOP | WS_VISIBLE)
#define PUSH  (BS_PUSHBUTTON | WS_TABSTOP | WS_VISIBLE)
static const DLGITEM_N props_items[] = {
    { 6, 4, 202, 72, -1, BS_GROUPBOX | WS_VISIBLE, "BUTTON", "Taskbar" },
    { 14, 16, 120, 10, IDC_ONTOP, CHECK, "BUTTON", "Always on &top" },
    { 14, 28, 120, 10, IDC_HIDE, CHECK, "BUTTON", "A&uto hide" },
    { 14, 40, 180, 10, IDC_SMALL, CHECK, "BUTTON", "Show &small icons in Start menu" },
    { 14, 52, 120, 10, IDC_CLOCK, CHECK, "BUTTON", "Show &Clock" },
    { 14, 64, 180, 10, IDC_VOLUME, CHECK, "BUTTON", "Show &volume icon" },
    { 6, 80, 202, 42, -1, BS_GROUPBOX | WS_VISIBLE, "BUTTON", "Start menu" },
    { 14, 90, 118, 10, -1, SS_LEFT | WS_VISIBLE, "STATIC", "The program groups:" },
    { 138, 88, 62, 13, IDC_GROUPS, PUSH, "BUTTON", "&Programs..." },
    { 14, 107, 118, 10, -1, SS_LEFT | WS_VISIBLE, "STATIC", "The list of documents:" },
    { 138, 105, 62, 13, IDC_CLEAR, PUSH, "BUTTON", "Cl&ear" },
    { 56, 128, 48, 13, IDOK, BS_DEFPUSHBUTTON | WS_TABSTOP | WS_VISIBLE, "BUTTON", "OK" },
    { 108, 128, 48, 13, IDCANCEL, PUSH, "BUTTON", "Cancel" },
    { 160, 128, 48, 13, IDC_APPLY, PUSH, "BUTTON", "&Apply" },
};

static void props_apply(HWND dlg)
{
    p98.on_top = IsDlgButtonChecked(dlg, IDC_ONTOP) != 0;
    p98.auto_hide = IsDlgButtonChecked(dlg, IDC_HIDE) != 0;
    p98.small_icons = IsDlgButtonChecked(dlg, IDC_SMALL) != 0;
    p98.clock = IsDlgButtonChecked(dlg, IDC_CLOCK) != 0;
    p98.volume = IsDlgButtonChecked(dlg, IDC_VOLUME) != 0;
    p98_save_settings();
    p98_bar_settings();
}

static BOOL CALLBACK PropsProc(HWND dlg, UINT msg, WPARAM wp, LPARAM lp)
{
    (void)lp;
    if (msg == WM_INITDIALOG) {
        CheckDlgButton(dlg, IDC_ONTOP, (UINT)p98.on_top);
        CheckDlgButton(dlg, IDC_HIDE, (UINT)p98.auto_hide);
        CheckDlgButton(dlg, IDC_SMALL, (UINT)p98.small_icons);
        CheckDlgButton(dlg, IDC_CLOCK, (UINT)p98.clock);
        CheckDlgButton(dlg, IDC_VOLUME, (UINT)p98.volume);
        p98_center(dlg);
        return TRUE;
    }
    if (msg != WM_COMMAND)
        return FALSE;
    switch (wp) {
    case IDOK:
    case IDC_APPLY:
        props_apply(dlg);
        if (wp == IDOK)
            EndDialog(dlg, IDOK);
        return TRUE;
    case IDCANCEL:
        EndDialog(dlg, IDCANCEL);
        return TRUE;
    case IDC_CLEAR:
        WritePrivateProfileString("Documents", NULL, NULL, P98_INI);
        EnableWindow(GetDlgItem(dlg, IDC_CLEAR), FALSE);
        return TRUE;
    case IDC_GROUPS:
        EndDialog(dlg, IDCANCEL);
        p98_open_folder(FOLD_PROGRAMS, "");
        return TRUE;
    }
    return FALSE;
}

void p98_bar_properties(HWND owner)
{
    static int open;
    if (open)
        return;
    open = 1;
    HWND was = GetActiveWindow();
    DialogBoxIndirectN(p98.inst, &props_tpl, props_items, owner, PropsProc);
    p98_back_to(was, owner);
    open = 0;
}

/* a dialog of owner's is over: the window active before it is again */
void p98_back_to(HWND was, HWND owner)
{
    if (GetActiveWindow() == owner && was != owner && IsWindow(was) && IsWindowVisible(was))
        SetActiveWindow(was);
}

/* ---------------------------------------------------------------- the mouse, the menus */

/* A menu of the bar has the keyboard, as its window is active for as long;
 * then the window that was is again, unless a command made another one */
static HWND take_keys(void)
{
    HWND was = GetActiveWindow();
    SetActiveWindow(p98.bar);
    return was == p98.bar ? 0 : was;
}

static void give_keys(HWND was)
{
    if (GetActiveWindow() == p98.bar)
        SetActiveWindow(was && IsWindow(was) && IsWindowVisible(was) ? was : p98.desk);
}

static void start_menu(void)
{
    RECT b;
    if (start_down)
        return;
    hide(0);
    tip_hide();
    start_down = 1;
    redraw_part(P_START);
    UpdateWindow(p98.bar);
    GetWindowRect(p98.bar, &b);
    HWND was = take_keys();
    int id = p98_start_menu(b.left + 2, b.top + 2);
    if (!IsWindow(p98.bar))
        return;
    give_keys(was);
    start_down = 0;
    if (GetAsyncKeyState(VK_LBUTTON) < 0)
        start_closed = GetTickCount();
    redraw_part(P_START);
    UpdateWindow(p98.bar);
    if (id)
        p98_start_command(id);
}

static void context_menu(int part, int x, int y)
{
    HMENU m = CreatePopupMenu();
    if (part == P_CLOCK)
        AppendMenu(m, MF_STRING, IDM_DATETIME, "&Adjust Date/Time");
    UINT some = ntasks ? MF_STRING : MF_STRING | MF_GRAYED;
    AppendMenu(m, some, IDM_CASCADE, "&Cascade Windows");
    AppendMenu(m, some, IDM_TILEH, "Tile Windows &Horizontally");
    AppendMenu(m, some, IDM_TILEV, "Tile Windows V&ertically");
    AppendMenu(m, MF_SEPARATOR, 0, NULL);
    AppendMenu(m, some, IDM_MINALL, "&Minimize All Windows");
    AppendMenu(m, MF_STRING, IDM_TASKLIST, "&Task List...");
    AppendMenu(m, MF_SEPARATOR, 0, NULL);
    AppendMenu(m, MF_STRING, IDM_PROPS, "P&roperties");
    if (p98.addon)
        AppendMenu(m, MF_STRING, IDM_CLOSE, "Close &PROG98");
    POINT p = { x, y };
    ClientToScreen(p98.bar, &p);
    HWND was = take_keys();
    int id = TrackPopupMenu(m, TPM_RIGHTBUTTON | TPM_RETURNCMD | TPM_BOTTOMALIGN, p.x, p.y, 0, p98.bar, NULL);
    DestroyMenu(m);
    give_keys(was);
    switch (id) {
    case IDM_CASCADE:  arrange(0, 1); break;
    case IDM_TILEH:    arrange(MDITILE_HORIZONTAL, 0); break;
    case IDM_TILEV:    arrange(MDITILE_VERTICAL, 0); break;
    case IDM_MINALL:   p98_minimize_all(); break;
    case IDM_TASKLIST: pm_run(p98.bar, "TASKMAN.EXE", 0); break;
    case IDM_PROPS:    p98_bar_properties(p98.bar); break;
    case IDM_DATETIME: p98_control(p98.bar, "Date/Time"); break;
    case IDM_CLOSE:    p98_end(); break;
    }
}

/* the mouse over a program's icon: the program's */
static void tray_mouse(int part, UINT msg)
{
    NOTIFYICONDATA nid;
    if (GetTrayIconN(part - P_TRAY, &nid) && (nid.uFlags & NIF_MESSAGE) && IsWindow(nid.hWnd))
        PostMessage(nid.hWnd, nid.uCallbackMessage, nid.uID, (LPARAM)msg);
}

static void mouse(HWND h, UINT msg, int x, int y)
{
    int part = part_at(x, y);
    if (msg != WM_MOUSEMOVE)
        tip_hide();
    if (part >= P_TRAY && !pressed)
        tray_mouse(part, msg);
    switch (msg) {
    case WM_MOUSEMOVE:
        if (pressed) {
            int in = part == pressed;
            if (in != pressed_in) {
                pressed_in = in;
                redraw_part(pressed);
            }
        } else if (part != tip_part) {
            tip_hide();
            tip_part = part;
        }
        break;
    case WM_LBUTTONDOWN:
    case WM_LBUTTONDBLCLK:
        if (part == P_START) {
            /* the click that closed the menu does not open it again */
            if (!start_closed || GetTickCount() - start_closed > 200)
                start_menu();
            start_closed = 0;
        } else if (part == P_CLOCK && msg == WM_LBUTTONDBLCLK) {
            p98_control(h, "Date/Time");
        } else if (part == P_LANG) {
            SetKeyboardLayoutN(!GetKeyboardLayoutN());
            redraw_part(P_LANG);
        } else if (part >= P_TASK && part < P_TRAY) {
            pressed = part;
            pressed_in = 1;
            redraw_part(part);
            SetCapture(h);
        }
        break;
    case WM_LBUTTONUP:
        if (pressed) {
            int was = pressed;
            pressed = 0;
            ReleaseCapture();
            redraw_part(was);
            if (part == was && was - P_TASK < ntasks)
                task_click(was - P_TASK);
        }
        break;
    case WM_RBUTTONUP:
        if (part >= P_TASK && part < P_TRAY) {
            POINT p = { x, y };
            HWND t = tasks[part - P_TASK].h;
            ClientToScreen(h, &p);
            if (IsIconic(t))
                SetActiveWindow(t);     /* it stays where it is */
            else
                switch_to(t);
            PostMessage(t, WM_POPUPSYSMENU, 0, MAKELPARAM(p.x, p.y));
        } else if (part < P_TRAY) {
            context_menu(part, x, y);
        }
        break;
    }
}

static void tick(HWND h)
{
    POINT p;
    RECT r;
    SYSTEMTIME_N t;
    char now[12];
    static int slow;
    GetCursorPos(&p);
    GetWindowRect(h, &r);
    int over = !covered && PtInRect(&r, p) && WindowFromPoint(p) == h;
    /* the text beside the mouse once it rests on a part */
    if (!over) {
        if (tip_part)
            tip_hide();
    } else if (tip_part && !pressed && !start_down) {
        if (++tip_ticks == 3)
            tip_show(tip_part);
        else if (tip_ticks == 3 + 5000 / TICK)
            ShowWindow(tip, SW_HIDE);
    }
    if (p98.auto_hide) {
        if (over || start_down || pressed || GetCapture() == h) {
            away = 0;
            hide(0);
        } else if (++away >= 3) {
            hide(1);
        }
    }
    GetLocalTimeN(&t);
    wsprintf(now, "%d:%02d", t.wHour, t.wMinute);
    if (strcmp(now, clock_text)) {
        lstrcpy(clock_text, now);
        redraw_part(P_CLOCK);
    }
    slow = (slow + 1) & 3;
    for (int i = 0; i < ntasks; i++)
        if (tasks[i].flash > 1 && !(slow & 1)) {
            tasks[i].flash--;
            redraw_part(P_TASK + i);
        }
    if (!slow)
        sync_tasks();                   /* what no message told of */
}

static void shell_hook(int code, HWND w)
{
    if (code == HSHELL_FLASH) {
        for (int i = 0; i < ntasks; i++)
            if (tasks[i].h == w && i != active_task() && !tasks[i].flash) {
                tasks[i].flash = 8;
                redraw_part(P_TASK + i);
            }
        return;
    }
    if (code == HSHELL_LANGUAGE) {
        redraw_part(P_LANG);
        return;
    }
    sync_tasks();
    if (code == HSHELL_REDRAW)          /* its icon perhaps */
        for (int i = 0; i < ntasks; i++)
            if (tasks[i].h == w)
                redraw_part(P_TASK + i);
}

static LRESULT CALLBACK BarProc(HWND h, UINT msg, WPARAM wp, LPARAM lp)
{
    static char folder[160];
    if (msg == msg_hook && msg_hook) {
        shell_hook((int)wp, (HWND)lp);
        return 0;
    }
    if (msg == msg_tray && msg_tray) {
        layout();
        return 0;
    }
    switch (msg) {
    case WM_ERASEBKGND:
        return 1;
    case WM_PAINT:
        paint(h);
        return 0;
    case WM_SIZE:
        if (h == p98.bar)
            layout();
        return 0;
    case WM_SYSCOLORCHANGE:
        InvalidateRect(h, NULL, FALSE);
        return 0;
    case WM_MOUSEACTIVATE:
        return MA_NOACTIVATE;
    case WM_MOUSEMOVE:
    case WM_LBUTTONDOWN:
    case WM_LBUTTONUP:
    case WM_LBUTTONDBLCLK:
    case WM_RBUTTONDOWN:
    case WM_RBUTTONUP:
    case WM_RBUTTONDBLCLK:
        if (hidden)
            hide(0);
        else
            mouse(h, msg, (short)LOWORD(lp), (short)HIWORD(lp));
        return 0;
    case WM_TIMER:
        tick(h);
        return 0;
    case WM_SYSCOMMAND:
        if ((wp & 0xFFF0) == SC_TASKLIST) {
            start_menu();
            return 0;
        }
        break;
    case WM_INITMENUPOPUP:
        p98_init_popup((HMENU)wp);
        return 0;
    case WM_P98_TRAY:
        if (lp == WM_LBUTTONDBLCLK || lp == WM_LBUTTONUP || lp == WM_RBUTTONUP) {
            static DWORD last;
            if (GetTickCount() - last > 700)    /* once for a double click */
                p98_control(h, "Volume");
            last = GetTickCount();
        }
        return 0;
    case WM_P98_OPEN:
        if (InSendMessage()) {          /* another PROG98's string: made here, later */
            lstrcpyn(folder, (LPCSTR)(intptr_t)lp, sizeof(folder));
            PostMessage(h, WM_P98_OPEN, 0, 0);
        } else {
            p98_run(h, folder[0] ? folder : "::computer");
        }
        return 0;
    case WM_CLOSE:
        return 0;
    case WM_QUERYENDSESSION:
        return TRUE;
    }
    return DefWindowProc(h, msg, wp, lp);
}

BOOL p98_bar_create(void)
{
    static const WORD bits[8] = { 0x5555, 0xAAAA, 0x5555, 0xAAAA, 0x5555, 0xAAAA, 0x5555, 0xAAAA };
    WNDCLASS wc;
    memset(&wc, 0, sizeof(wc));
    wc.style = CS_DBLCLKS;
    wc.lpfnWndProc = BarProc;
    wc.hInstance = p98.inst;
    wc.hCursor = LoadCursor(0, IDC_ARROW);
    wc.lpszClassName = "Shell_TrayWnd";
    if (!RegisterClass(&wc))
        return FALSE;
    wc.style = CS_SAVEBITS;
    wc.lpfnWndProc = TipProc;
    wc.lpszClassName = "tooltips_class";
    if (!RegisterClass(&wc))
        return FALSE;
    LOGFONT lf;
    memset(&lf, 0, sizeof(lf));
    GetObject(GetStockObject(ANSI_VAR_FONT), sizeof(lf), &lf);
    lf.lfWeight = FW_BOLD;
    bold = CreateFontIndirect(&lf);
    if (!bold)
        bold = GetStockObject(SYSTEM_FONT);
    HBITMAP bm = CreateBitmap(8, 8, 1, 1, bits);
    checks = bm ? CreatePatternBrush(bm) : 0;
    if (bm)
        DeleteObject(bm);
    msg_hook = RegisterWindowMessage("SHELLHOOK");
    msg_tray = RegisterWindowMessage("TrayNotify");
    p98.bar = CreateWindowEx(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TOPMOST, "Shell_TrayWnd", "", WS_POPUP,
                             0, GetSystemMetrics(SM_CYSCREEN) - BAR_H, GetSystemMetrics(SM_CXSCREEN), BAR_H,
                             0, 0, p98.inst, NULL);
    if (!p98.bar)
        return FALSE;
    SetTaskmanWindow(p98.bar);
    RegisterShellHookWindow(p98.bar);
    SYSTEMTIME_N t;
    GetLocalTimeN(&t);
    wsprintf(clock_text, "%d:%02d", t.wHour, t.wMinute);
    p98_bar_settings();
    sync_tasks();
    ShowWindow(p98.bar, SW_SHOWNOACTIVATE);
    SetTimer(p98.bar, 1, TICK, NULL);
    /* programs with an icon beside a clock that was not there put it now */
    PostMessage(HWND_BROADCAST, RegisterWindowMessage("TaskbarCreated"), 0, 0);
    return TRUE;
}
