/*
 * progman.c - PROGMAN.EXE, the Program Manager: the shell WINN.EXE starts
 * when SYSTEM.INI says nothing else, as in Windows 3.x. Closing it ends the
 * Windows session.
 *
 * An MDI frame: every program group is a child window with its items as
 * icons; groups can be moved, sized, minimized, maximized, cascaded and
 * tiled (Window menu).
 *
 * Groups and items live in PROGMAN.INI (text, not the .GRP files of
 * Windows 3.x):
 *
 *   [Settings]
 *   Window=left top right bottom maximized
 *   MinOnRun=0
 *   [Group1]
 *   Name=Main
 *   Window=left top right bottom state      (0 normal, 1 maximized, 2 minimized)
 *   Item1=Demo,DEMO.EXE
 *
 * On the first start the Main group gets every Windows application found
 * next to WINN.EXE. Items use the standard application icon (no resources
 * yet).
 *
 * As Windows' Program Manager it is a DDE server (DDEML.DLL): service and
 * topic PROGMAN, the commands setup programs send it ([CreateGroup],
 * [ShowGroup], [AddItem], [DeleteItem], [ReplaceItem], [DeleteGroup],
 * [Reload], [ExitProgman]: nothing, it is the shell) and the item Groups
 * (their names, a line each), for DDEML's clients and those speaking DDE's
 * messages themselves (WM_DDE_INITIATE, EXECUTE, REQUEST, TERMINATE).
 */
#include <string.h>
#include "windows.h"
#include "pmgroup.h"

#define IDM_OPEN    101
#define IDM_NEWITEM 102
#define IDM_NEWGRP  103
#define IDM_PROPS   104
#define IDM_DELETE  105
#define IDM_RUN     106
#define IDM_EXIT    107
#define IDM_MINRUN  108
#define IDM_ABOUT   109
#define IDM_CASCADE 110
#define IDM_TILE    111
#define IDM_ARRANGE 112
#define IDM_FIRSTCHILD 1000

#define WM_RUN_STARTUP (WM_USER + 1)

static HINSTANCE hinst;
static HWND      hframe, hclient;
static int       min_on_run;
static int       line_h = 16, cell_w = 80, cell_h = 80;
static int       creating = -1;     /* group whose window is being made */

/* ---------------------------------------------------------------- PROGMAN.INI */

static void group_state(pm_group *gr)
{
    if (!gr->hwnd)
        return;
    gr->state = IsIconic(gr->hwnd) ? 2 : IsZoomed(gr->hwnd) ? 1 : 0;
}

static RECT frame_normal;           /* restored frame position */

static void save_settings(void)
{
    char val[48];
    wsprintf(val, "%d", min_on_run);
    WritePrivateProfileString("Settings", "MinOnRun", val, INI);
    if (!IsRectEmpty(&frame_normal)) {
        wsprintf(val, "%d %d %d %d %d", frame_normal.left, frame_normal.top,
                 frame_normal.right, frame_normal.bottom, IsZoomed(hframe) ? 1 : 0);
        WritePrivateProfileString("Settings", "Window", val, INI);
    }
}

/* ---------------------------------------------------------------- groups */

static pm_group *group_of(HWND h)
{
    for (int g = 0; g < pm_ngroups; g++)
        if (pm_groups[g].hwnd == h)
            return &pm_groups[g];
    return NULL;
}

static pm_group *active_group(void)
{
    HWND a = (HWND)LOWORD(SendMessage(hclient, WM_MDIGETACTIVE, 0, 0));
    return a ? group_of(a) : NULL;
}

static void layout(pm_group *gr)
{
    RECT rc;
    GetClientRect(gr->hwnd, &rc);
    gr->cols = (rc.right - 4) / cell_w;
    if (gr->cols < 1)
        gr->cols = 1;
    int rows = (gr->n + gr->cols - 1) / gr->cols;
    gr->doc_h = 4 + rows * cell_h;
    int max = gr->doc_h > rc.bottom ? gr->doc_h - rc.bottom : 0;
    if (gr->scroll > max)
        gr->scroll = max;
    SetScrollRange(gr->hwnd, SB_VERT, 0, max, FALSE);
    SetScrollPos(gr->hwnd, SB_VERT, gr->scroll, TRUE);
}

static void item_rect(pm_group *gr, int i, RECT *r)
{
    int x = 2 + (i % gr->cols) * cell_w;
    int y = 4 + (i / gr->cols) * cell_h - gr->scroll;
    SetRect(r, x, y, x + cell_w, y + cell_h);
}

static void scroll_to(pm_group *gr, int y)
{
    RECT rc;
    GetClientRect(gr->hwnd, &rc);
    int max = gr->doc_h > rc.bottom ? gr->doc_h - rc.bottom : 0;
    if (y > max) y = max;
    if (y < 0) y = 0;
    if (y == gr->scroll)
        return;
    gr->scroll = y;
    SetScrollPos(gr->hwnd, SB_VERT, y, TRUE);
    InvalidateRect(gr->hwnd, NULL, TRUE);
}

static void set_sel(pm_group *gr, int i)
{
    if (i == gr->sel)
        return;
    gr->sel = i;
    InvalidateRect(gr->hwnd, NULL, FALSE);
    if (i < 0)
        return;
    RECT r, rc;
    item_rect(gr, i, &r);
    GetClientRect(gr->hwnd, &rc);
    if (r.top < 0)
        scroll_to(gr, gr->scroll + r.top - 4);
    else if (r.bottom > rc.bottom)
        scroll_to(gr, gr->scroll + r.bottom - rc.bottom + 4);
}

static void paint_group(pm_group *gr, HDC dc)
{
    RECT rc;
    GetClientRect(gr->hwnd, &rc);
    FillRect(dc, &rc, (HBRUSH)(COLOR_WINDOW + 1));
    int focus = GetFocus() == gr->hwnd;
    SetBkMode(dc, TRANSPARENT);
    for (int i = 0; i < gr->n; i++) {
        RECT c;
        item_rect(gr, i, &c);
        if (c.bottom < 0 || c.top > rc.bottom)
            continue;
        DrawIcon(dc, c.left + (cell_w - 32) / 2, c.top + 4, pm_item_icon(&gr->it[i]));
        RECT t = { c.left + 2, c.top + 40, c.right - 2, c.bottom };
        RECT m = t;
        DrawText(dc, gr->it[i].desc, -1, &m, DT_CALCRECT | DT_WORDBREAK | DT_NOPREFIX);
        int tw = m.right - m.left;
        m.left = t.left + ((t.right - t.left) - tw) / 2;
        m.right = m.left + tw;
        if (m.bottom > t.bottom)
            m.bottom = t.bottom;
        int sel = i == gr->sel && focus;
        if (sel) {
            RECT b = { m.left - 1, m.top, m.right + 1, m.bottom };
            FillRect(dc, &b, (HBRUSH)(COLOR_HIGHLIGHT + 1));
        }
        SetTextColor(dc, GetSysColor(sel ? COLOR_HIGHLIGHTTEXT : COLOR_WINDOWTEXT));
        DrawText(dc, gr->it[i].desc, -1, &t, DT_CENTER | DT_WORDBREAK | DT_NOPREFIX);
    }
}

static int hit_item(pm_group *gr, int x, int y)
{
    POINT p = { x, y };
    for (int i = 0; i < gr->n; i++) {
        RECT c;
        item_rect(gr, i, &c);
        if (PtInRect(&c, p))
            return i;
    }
    return -1;
}

/* the group's restored position, in client coordinates */
static void remember_normal(pm_group *gr)
{
    if (!gr->hwnd || IsIconic(gr->hwnd) || IsZoomed(gr->hwnd))
        return;
    RECT r;
    GetWindowRect(gr->hwnd, &r);
    POINT a = { r.left, r.top }, b = { r.right, r.bottom };
    ScreenToClient(hclient, &a);
    ScreenToClient(hclient, &b);
    SetRect(&gr->normal, a.x, a.y, b.x, b.y);
}

static int open_group_window(int g)
{
    pm_group *gr = &pm_groups[g];
    MDICREATESTRUCT cs;
    cs.szClass = "PMGroup";
    cs.szTitle = gr->name;
    cs.hOwner = hinst;
    if (!IsRectEmpty(&gr->normal)) {
        cs.x = gr->normal.left;
        cs.y = gr->normal.top;
        cs.cx = gr->normal.right - gr->normal.left;
        cs.cy = gr->normal.bottom - gr->normal.top;
    } else {
        RECT rc;
        GetClientRect(hclient, &rc);
        int d = 22;
        cs.x = cs.y = (g % 6) * d;
        cs.cx = rc.right * 2 / 3;
        cs.cy = rc.bottom / 2;
    }
    cs.style = WS_VSCROLL | (gr->state == 2 ? WS_MINIMIZE : gr->state == 1 ? WS_MAXIMIZE : 0);
    cs.lParam = 0;
    creating = g;
    HWND h = (HWND)SendMessage(hclient, WM_MDICREATE, 0, (LPARAM)(intptr_t)&cs);
    creating = -1;
    return h != 0;
}

static void show_group(int g, int cmd)
{
    pm_group *gr = &pm_groups[g];
    if (!gr->hwnd)
        return;
    if (cmd == SW_MINIMIZE || cmd == SW_SHOWMINIMIZED || cmd == SW_SHOWMINNOACTIVE)
        ShowWindow(gr->hwnd, SW_MINIMIZE);
    else if (cmd == SW_SHOWMAXIMIZED)
        SendMessage(hclient, WM_MDIMAXIMIZE, gr->hwnd, 0);
    else if (IsIconic(gr->hwnd))
        SendMessage(hclient, WM_MDIRESTORE, gr->hwnd, 0);
    if (cmd != SW_SHOWNOACTIVATE && cmd != SW_SHOWMINNOACTIVE)
        SendMessage(hclient, WM_MDIACTIVATE, gr->hwnd, 0);
}

/* what pmgroup.c has the shell do */
static void close_group(HWND h)
{
    if (h)
        SendMessage(hclient, WM_MDIDESTROY, h, 0);
}

static void group_changed(pm_group *gr)
{
    layout(gr);
    InvalidateRect(gr->hwnd, NULL, TRUE);
}

static const pm_shell shell = {
    "Program Manager", open_group_window, close_group, show_group, group_changed, group_state
};

/* ---------------------------------------------------------------- commands */

static void run(const char *cmd, int minimized)
{
    if (pm_run(hframe, cmd, minimized) && min_on_run)
        ShowWindow(hframe, SW_MINIMIZE);
}

static void run_startup_item(const char *cmd) { pm_run(hframe, cmd, 1); }

static void new_item(void)
{
    pm_group *gr = active_group();
    if (!gr) {
        MessageBox(hframe, "Open or create a program group first.", "Program Manager",
                   MB_OK | MB_ICONINFORMATION);
        return;
    }
    if (gr->n >= MAXITEMS) {
        MessageBox(hframe, "This group is full.", "Program Manager", MB_OK | MB_ICONEXCLAMATION);
        return;
    }
    pm_item it = { "", "", 0, 0 };
    if (!pm_edit_item(hframe, &it))
        return;
    gr->it[gr->n] = it;
    gr->n++;
    pm_items_changed(gr);
    set_sel(gr, gr->n - 1);
}

static void new_group(void)
{
    if (pm_ngroups >= MAXGROUPS) {
        MessageBox(hframe, "There are too many groups.", "Program Manager", MB_OK | MB_ICONEXCLAMATION);
        return;
    }
    char name[32] = "";
    if (pm_edit_group(hframe, name, sizeof(name)))
        pm_add_group(name);
}

static void properties(void)
{
    pm_group *gr = active_group();
    if (!gr)
        return;
    if (gr->sel >= 0 && !IsIconic(gr->hwnd)) {
        if (pm_edit_item(hframe, &gr->it[gr->sel]))
            pm_items_changed(gr);
    } else if (pm_edit_group(hframe, gr->name, sizeof(gr->name))) {
        SetWindowText(gr->hwnd, gr->name);
        pm_save();
    }
}

static void delete_selected(void)
{
    pm_group *gr = active_group();
    if (!gr)
        return;
    char msg[96];
    if (gr->sel >= 0 && !IsIconic(gr->hwnd)) {
        wsprintf(msg, "Are you sure you want to delete the item '%s'?", gr->it[gr->sel].desc);
        if (MessageBox(hframe, msg, "Delete", MB_YESNO | MB_ICONQUESTION) != IDYES)
            return;
        pm_remove_item(gr, gr->sel);
    } else {
        wsprintf(msg, "Are you sure you want to delete the group '%s'?", gr->name);
        if (MessageBox(hframe, msg, "Delete", MB_YESNO | MB_ICONQUESTION) != IDYES)
            return;
        pm_delete_group((int)(gr - pm_groups));
    }
}

static void open_selected(void)
{
    pm_group *gr = active_group();
    if (!gr)
        return;
    if (IsIconic(gr->hwnd)) {
        SendMessage(hclient, WM_MDIRESTORE, gr->hwnd, 0);
        return;
    }
    if (gr->sel >= 0)
        run(gr->it[gr->sel].cmd, 0);
}

/* Commit the shutdown while the confirmation is still on screen.
 * Closing a MessageBox first exposes the MDI frame during slow INI writes. */
static BOOL CALLBACK ExitProc(HWND dlg, UINT msg, WPARAM wp, LPARAM lp)
{
    (void)lp;
    if (msg == WM_INITDIALOG)
        return TRUE;
    if (msg == WM_COMMAND) {
        if (wp == IDOK) {
            if (ExitWindows(0, 0))
                EndDialog(dlg, IDOK);
            return TRUE;
        }
        if (wp == IDCANCEL) {
            EndDialog(dlg, IDCANCEL);
            return TRUE;
        }
    }
    return FALSE;
}

static void exit_windows(void)
{
    DWORD units = GetDialogBaseUnits();
    int sw = GetSystemMetrics(SM_CXSCREEN) * 4 / LOWORD(units);
    int sh = GetSystemMetrics(SM_CYSCREEN) * 8 / HIWORD(units);
    const DLGTEMPLATE_N tpl = {
        WS_POPUP | WS_CAPTION | WS_SYSMENU | DS_MODALFRAME | DS_ABSALIGN,
        4, (sw - 216) / 2, (sh - 62) / 2, 216, 62,
        NULL, NULL, "Exit Windows", 0, NULL
    };
    static const DLGITEM_N items[] = {
        { 8, 8, 16, 16, -1, SS_ICON | WS_VISIBLE, "STATIC", "#32516" },
        { 30, 10, 174, 16, -1, SS_LEFT | WS_VISIBLE, "STATIC",
          "This will end your Windows session." },
        { 62, 38, 40, 14, IDOK, BS_DEFPUSHBUTTON | WS_TABSTOP | WS_VISIBLE,
          "BUTTON", "OK" },
        { 114, 38, 40, 14, IDCANCEL, BS_PUSHBUTTON | WS_TABSTOP | WS_VISIBLE,
          "BUTTON", "Cancel" },
    };
    DialogBoxIndirectN(hinst, &tpl, items, hframe, ExitProc);
}

static void key(pm_group *gr, int vk)
{
    int n = gr->n, i = gr->sel, cols = gr->cols;
    switch (vk) {
    case VK_RETURN: open_selected(); return;
    case VK_DELETE: delete_selected(); return;
    case VK_TAB:                    /* Ctrl+Tab: next group, as Ctrl+F6 */
        if (GetKeyState(VK_CONTROL) < 0)
            SendMessage(hclient, WM_MDINEXT, gr->hwnd, GetKeyState(VK_SHIFT) < 0);
        return;
    case VK_LEFT:  i = i > 0 ? i - 1 : 0; break;
    case VK_RIGHT: i = i + 1 < n ? i + 1 : n - 1; break;
    case VK_UP:    i = i - cols >= 0 ? i - cols : i; break;
    case VK_DOWN:  i = i < 0 ? 0 : (i + cols < n ? i + cols : i); break;
    case VK_HOME:  i = 0; break;
    case VK_END:   i = n - 1; break;
    default: return;
    }
    if (n)
        set_sel(gr, i < 0 ? 0 : i);
}

/* ---------------------------------------------------------------- windows */

static LRESULT CALLBACK GroupProc(HWND h, UINT msg, WPARAM wp, LPARAM lp)
{
    pm_group *gr = group_of(h);
    if (!gr && msg == WM_CREATE && creating >= 0) {
        gr = &pm_groups[creating];
        gr->hwnd = h;
    }
    if (gr) {
        switch (msg) {
        case WM_CREATE:
            return 0;
        case WM_SIZE:
            if (wp != SIZE_MINIMIZED) {
                layout(gr);
                InvalidateRect(h, NULL, TRUE);
            }
            remember_normal(gr);
            break;
        case WM_MOVE:
            remember_normal(gr);
            break;
        case WM_SETFOCUS:
        case WM_KILLFOCUS:
            InvalidateRect(h, NULL, FALSE);
            break;
        case WM_ERASEBKGND:
            return 1;
        case WM_PAINT: {
            PAINTSTRUCT ps;
            HDC dc = BeginPaint(h, &ps);
            if (!IsIconic(h))
                paint_group(gr, dc);
            EndPaint(h, &ps);
            return 0;
        }
        case WM_LBUTTONDOWN:
        case WM_LBUTTONDBLCLK: {
            int i = hit_item(gr, (short)LOWORD(lp), (short)HIWORD(lp));
            set_sel(gr, i);
            if (msg == WM_LBUTTONDBLCLK && i >= 0)
                run(gr->it[i].cmd, 0);
            return 0;
        }
        case WM_KEYDOWN:
            key(gr, (int)wp);
            return 0;
        case WM_VSCROLL: {
            RECT rc;
            GetClientRect(h, &rc);
            switch (wp) {
            case SB_LINEUP:   scroll_to(gr, gr->scroll - line_h); break;
            case SB_LINEDOWN: scroll_to(gr, gr->scroll + line_h); break;
            case SB_PAGEUP:   scroll_to(gr, gr->scroll - rc.bottom); break;
            case SB_PAGEDOWN: scroll_to(gr, gr->scroll + rc.bottom); break;
            case SB_THUMBTRACK:
            case SB_THUMBPOSITION: scroll_to(gr, (short)LOWORD(lp)); break;
            }
            return 0;
        }
        case WM_CLOSE:              /* closing a group minimizes it, as in Windows 3.x */
            SendMessage(h, WM_SYSCOMMAND, SC_MINIMIZE, 0);
            return 0;
        case WM_DESTROY:
            gr->hwnd = 0;
            break;
        }
    }
    return DefMDIChildProc(h, msg, wp, lp);
}

static LRESULT CALLBACK FrameProc(HWND h, UINT msg, WPARAM wp, LPARAM lp)
{
    if (pm_dde_is(msg))
        return pm_dde_message(h, msg, wp, lp);
    switch (msg) {
    case WM_CREATE: {
        hframe = h;
        HDC dc = GetDC(h);
        TEXTMETRIC tm;
        GetTextMetrics(dc, &tm);
        ReleaseDC(h, dc);
        line_h = tm.tmHeight;
        cell_h = 40 + 2 * line_h + 4;
        CLIENTCREATESTRUCT cc;
        cc.hWindowMenu = GetSubMenu(GetMenu(h), 2);
        cc.idFirstChild = IDM_FIRSTCHILD;
        hclient = CreateWindow("MDICLIENT", NULL, WS_CHILD | WS_CLIPCHILDREN | WS_VISIBLE,
                               0, 0, 0, 0, h, (HMENU)1, hinst, (LPVOID)&cc);
        return hclient ? 0 : -1;
    }
    case WM_RUN_STARTUP:
        pm_run_startup(run_startup_item);
        return 0;
    case WM_SIZE:
    case WM_MOVE:
        if (!IsIconic(h) && !IsZoomed(h))
            GetWindowRect(h, &frame_normal);
        break;
    case WM_INITMENUPOPUP: {
        HMENU m = (HMENU)wp;
        pm_group *gr = active_group();
        int has_item = gr && gr->sel >= 0 && !IsIconic(gr->hwnd);
        EnableMenuItem(m, IDM_OPEN, gr ? MF_ENABLED : MF_GRAYED);
        EnableMenuItem(m, IDM_PROPS, gr ? MF_ENABLED : MF_GRAYED);
        EnableMenuItem(m, IDM_DELETE, gr ? MF_ENABLED : MF_GRAYED);
        EnableMenuItem(m, IDM_NEWITEM, gr ? MF_ENABLED : MF_GRAYED);
        (void)has_item;
        CheckMenuItem(m, IDM_MINRUN, min_on_run ? MF_CHECKED : MF_UNCHECKED);
        return 0;
    }
    case WM_COMMAND:
        switch (wp) {
        case IDM_OPEN:    open_selected(); return 0;
        case IDM_NEWITEM: new_item(); return 0;
        case IDM_NEWGRP:  new_group(); return 0;
        case IDM_PROPS:   properties(); return 0;
        case IDM_DELETE:  delete_selected(); return 0;
        case IDM_RUN: {
            char cmd[80] = "";
            int minimized;
            if (pm_ask_run(h, cmd, sizeof(cmd), &minimized))
                run(cmd, minimized);
            return 0;
        }
        case IDM_EXIT:    exit_windows(); return 0;
        case IDM_MINRUN:
            min_on_run = !min_on_run;
            save_settings();
            return 0;
        case IDM_CASCADE: SendMessage(hclient, WM_MDICASCADE, 0, 0); return 0;
        case IDM_TILE:    SendMessage(hclient, WM_MDITILE, MDITILE_VERTICAL, 0); return 0;
        case IDM_ARRANGE: SendMessage(hclient, WM_MDIICONARRANGE, 0, 0); return 0;
        case IDM_ABOUT: {
            char drv[64], text[256];
            UINT colors = GetDisplayDriverInfoN(drv, sizeof(drv));
            HDC dc = GetDC(h);
            wsprintf(text, "Program Manager\nNative Windows 3.x API for murm386.\n\n"
                           "Display: %s\n%d x %d, %u colours\nTasks running: %u",
                     drv, GetDeviceCaps(dc, HORZRES), GetDeviceCaps(dc, VERTRES), colors,
                     GetNumTasks());
            ReleaseDC(h, dc);
            MessageBox(h, text, "About Program Manager", MB_OK | MB_ICONINFORMATION);
            return 0;
        }
        }
        break;
    case WM_CLOSE:                  /* the shell: closing it ends Windows */
        exit_windows();
        return 0;
    case WM_ENDSESSION:
        if (wp) {
            pm_save();
            save_settings();
        }
        return 0;
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    }
    return DefFrameProc(h, hclient, msg, wp, lp);
}

int PASCAL WinMain(HINSTANCE inst, HINSTANCE prev, LPSTR cmd, int show)
{
    (void)cmd;
    hinst = inst;
    if (!prev) {
        WNDCLASS wc = { 0 };
        wc.lpfnWndProc = FrameProc;
        wc.hInstance = inst;
        wc.hIcon = LoadIcon(inst, MAKEINTRESOURCE(1));   /* its own icon */
        wc.hCursor = LoadCursor(0, IDC_ARROW);
        wc.hbrBackground = (HBRUSH)(COLOR_APPWORKSPACE + 1);
        wc.lpszClassName = "Progman";
        if (!RegisterClass(&wc))
            return 1;
        wc.style = CS_DBLCLKS;
        wc.lpfnWndProc = GroupProc;
        wc.hbrBackground = (HBRUSH)(COLOR_WINDOW + 1);
        wc.lpszClassName = "PMGroup";
        if (!RegisterClass(&wc))
            return 1;
    }
    pm_init(&shell, inst);
    pm_load();
    if (!pm_ngroups)
        pm_make_main();
    min_on_run = (int)GetPrivateProfileInt("Settings", "MinOnRun", 0, INI);

    HMENU file = CreatePopupMenu();
    AppendMenu(file, MF_STRING, IDM_OPEN, "&Open\tEnter");
    AppendMenu(file, MF_STRING, IDM_NEWITEM, "New Program &Item...");
    AppendMenu(file, MF_STRING, IDM_NEWGRP, "New Program &Group...");
    AppendMenu(file, MF_STRING, IDM_PROPS, "&Properties...");
    AppendMenu(file, MF_STRING, IDM_DELETE, "&Delete\tDel");
    AppendMenu(file, MF_SEPARATOR, 0, NULL);
    AppendMenu(file, MF_STRING, IDM_RUN, "&Run...");
    AppendMenu(file, MF_SEPARATOR, 0, NULL);
    AppendMenu(file, MF_STRING, IDM_EXIT, "E&xit Windows...");
    HMENU opts = CreatePopupMenu();
    AppendMenu(opts, MF_STRING, IDM_MINRUN, "&Minimize on Use");
    HMENU win = CreatePopupMenu();
    AppendMenu(win, MF_STRING, IDM_CASCADE, "&Cascade\tShift+F5");
    AppendMenu(win, MF_STRING, IDM_TILE, "&Tile\tShift+F4");
    AppendMenu(win, MF_STRING, IDM_ARRANGE, "&Arrange Icons");
    HMENU help = CreatePopupMenu();
    AppendMenu(help, MF_STRING, IDM_ABOUT, "&About Program Manager...");
    HMENU bar = CreateMenu();
    AppendMenu(bar, MF_POPUP, (UINT)file, "&File");
    AppendMenu(bar, MF_POPUP, (UINT)opts, "&Options");
    AppendMenu(bar, MF_POPUP, (UINT)win, "&Window");
    AppendMenu(bar, MF_POPUP, (UINT)help, "&Help");

    static const ACCEL_N keys[] = {
        { FVIRTKEY | FSHIFT, VK_F5, IDM_CASCADE },
        { FVIRTKEY | FSHIFT, VK_F4, IDM_TILE },
    };
    HACCEL acc = CreateAcceleratorTableN(keys, 2);

    /* the saved position, or most of the screen */
    int x = 20, y = 20, w = GetSystemMetrics(SM_CXSCREEN) - 40, hgt = GetSystemMetrics(SM_CYSCREEN) - 60;
    int max = 0;
    char pos[48];
    int v[5];
    if (GetPrivateProfileString("Settings", "Window", "", pos, sizeof(pos), INI)) {
        int k = pm_numbers(pos, v, 5);
        if (k >= 4 && v[2] - v[0] >= 100 && v[3] - v[1] >= 60) {
            x = v[0]; y = v[1]; w = v[2] - v[0]; hgt = v[3] - v[1];
            max = k == 5 && v[4];
        }
    }
    HWND h = CreateWindow("Progman", "Program Manager", WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN,
                          x, y, w, hgt, 0, bar, inst, NULL);
    if (!h)
        return 1;
    ShowWindow(h, max ? SW_SHOWMAXIMIZED : show);
    /* the groups: minimized ones first, the first group ends on top, active */
    for (int g = pm_ngroups - 1; g >= 0; g--)
        if (pm_groups[g].state == 2)
            open_group_window(g);
    for (int g = pm_ngroups - 1; g >= 0; g--)
        if (pm_groups[g].state != 2)
            open_group_window(g);
    UpdateWindow(h);
    pm_dde_start();
    /* Defer startup until the frame, groups and DDE service are ready. */
    if (!prev)
        PostMessage(h, WM_RUN_STARTUP, 0, 0);

    MSG m;
    while (GetMessage(&m, 0, 0, 0)) {
        if (TranslateMDISysAccel(hclient, &m) || TranslateAccelerator(h, acc, &m))
            continue;
        TranslateMessage(&m);
        DispatchMessage(&m);
    }
    DestroyAcceleratorTableN(acc);
    pm_dde_stop();
    return (int)m.wParam;
}
