/*
 * p98menu.c - PROG98's Start menu: Programs (the groups of PROGMAN.INI, an
 * item's icon read as its group is first opened), Documents (the last ones
 * opened from PROG98), Settings, Help, Run, Shut Down.
 *
 * Copyright (c) 2026 murm386 contributors. MIT License.
 */
#include <string.h>
#include "windows.h"
#include "commdlg.h"
#include "prog98.h"

#define MAXDOCS     12

#define IDM_HELP     1
#define IDM_RUN      2
#define IDM_SHUTDOWN 3
#define IDM_CONTROL  4
#define IDM_PRINTERS 5
#define IDM_TASKBAR  6
#define IDM_GROUPS   7
#define IDM_WINFILE  8
#define IDM_COMPUTER 9
#define IDM_DOC      0x100
#define IDM_ITEM     0x200          /* + the group * MAXITEMS + the item */

static HMENU group_menu[MAXGROUPS];     /* while the menu is open */

/* ---------------------------------------------------------------- Documents */

static int doc_get(int i, char *out, int size)
{
    char key[12];
    wsprintf(key, "Doc%d", i + 1);
    return GetPrivateProfileString("Documents", key, "", out, size, P98_INI) != 0;
}

void p98_doc_opened(const char *path)
{
    static char docs[MAXDOCS][96];
    char key[12];
    int n = 1;
    lstrcpyn(docs[0], path, sizeof(docs[0]));
    for (int i = 0; i < MAXDOCS && n < MAXDOCS; i++)
        if (!doc_get(i, docs[n], sizeof(docs[0])))
            break;
        else if (lstrcmpi(docs[n], docs[0]))
            n++;
        else if (n == 1)
            return;                     /* it is the last one already */
    for (int i = 0; i < n; i++) {
        wsprintf(key, "Doc%d", i + 1);
        WritePrivateProfileString("Documents", key, docs[i], P98_INI);
    }
}

/* ---------------------------------------------------------------- the menu */

/* a name as an item's text: its & doubled */
static void menu_text(const char *s, char *out, int size)
{
    int n = 0;
    for (; *s && n < size - 2; s++) {
        if (*s == '&')
            out[n++] = '&';
        out[n++] = *s;
    }
    out[n] = 0;
}

static void add(HMENU m, UINT flags, UINT id, const char *text, HICON icon)
{
    if (AppendMenu(m, MF_STRING | flags, id, text) && icon)
        SetMenuItemIconN(m, (UINT)GetMenuItemCount(m) - 1, MF_BYPOSITION, icon);
}

void p98_init_popup(HMENU menu)
{
    for (int g = 0; g < MAXGROUPS; g++) {
        if (!menu || group_menu[g] != menu)
            continue;
        group_menu[g] = 0;              /* once */
        if (g >= pm_ngroups || !pm_groups[g].n)
            return;
        pm_group *gr = &pm_groups[g];
        HCURSOR was = SetCursor(LoadCursor(0, IDC_WAIT));
        DeleteMenu(menu, 0, MF_BYPOSITION);
        for (int i = 0; i < gr->n; i++) {
            char t[68];
            menu_text(gr->it[i].desc, t, sizeof(t));
            add(menu, 0, (UINT)(IDM_ITEM + g * MAXITEMS + i), t, pm_item_icon(&gr->it[i]));
        }
        SetCursor(was);
        return;
    }
}

static HMENU icon_menu(int size)
{
    HMENU m = CreatePopupMenu();
    SetMenuLookN(m, size, 0, 0);
    return m;
}

static int is_there(const char *program)
{
    char path[160];
    OFSTRUCT of;
    pm_program_path(program, path, sizeof(path));
    return OpenFile(path, &of, OF_EXIST) != HFILE_ERROR;
}

/* "PROG98" from the foot up, for the strip at the menu's left */
#define STRIP_W 21
static HBITMAP make_strip(COLORREF back)
{
    static const char a[] = "PROG", b[] = "98";
    HDC screen = GetDC(0), from = CreateCompatibleDC(screen), to = CreateCompatibleDC(screen);
    LOGFONT lf;
    memset(&lf, 0, sizeof(lf));
    lf.lfHeight = -16;
    lf.lfWeight = FW_BOLD;
    lstrcpy(lf.lfFaceName, "Arial");
    HFONT heavy = CreateFontIndirect(&lf);
    lf.lfWeight = FW_NORMAL;
    HFONT light = CreateFontIndirect(&lf);
    SelectObject(from, heavy ? heavy : GetStockObject(SYSTEM_FONT));
    int wa = LOWORD(GetTextExtent(from, a, 4));
    SIZE sz;
    GetTextExtentPoint(from, a, 4, &sz);
    int len = wa + 40;
    HBITMAP flat = CreateCompatibleBitmap(screen, len, STRIP_W), up = CreateCompatibleBitmap(screen, STRIP_W, len);
    HGDIOBJ f0 = flat ? SelectObject(from, flat) : 0, t0 = up ? SelectObject(to, up) : 0;
    if (flat && up) {
        RECT r = { 0, 0, len, STRIP_W };
        HBRUSH br = CreateSolidBrush(back);
        FillRect(from, &r, br);
        DeleteObject(br);
        SetBkMode(from, TRANSPARENT);
        SetTextColor(from, RGB(192, 192, 192));
        TextOut(from, 6, (STRIP_W - sz.cy) / 2, a, 4);
        SelectObject(from, light ? light : GetStockObject(SYSTEM_FONT));
        SetTextColor(from, RGB(255, 255, 255));
        TextOut(from, 6 + wa, (STRIP_W - sz.cy) / 2, b, 2);
        for (int x = 0; x < len; x++)
            for (int y = 0; y < STRIP_W; y++)
                SetPixel(to, y, len - 1 - x, GetPixel(from, x, y));
    }
    if (f0)
        SelectObject(from, f0);
    if (t0)
        SelectObject(to, t0);
    DeleteDC(from);
    DeleteDC(to);
    ReleaseDC(0, screen);
    if (flat)
        DeleteObject(flat);
    if (heavy)
        DeleteObject(heavy);
    if (light)
        DeleteObject(light);
    return up;
}

int p98_start_menu(int x, int y, UINT align)
{
    static HBITMAP strip;
    COLORREF back = RGB(0, 0, 128);
    int size = p98.small_icons ? 16 : 32;
    char t[100];
    if (p98.addon) {                    /* the other shell's groups as they are now */
        for (int g = 0; g < pm_ngroups; g++)
            for (int i = 0; i < pm_groups[g].n; i++)
                pm_forget_icon(&pm_groups[g].it[i]);
        pm_load();
    }
    if (!strip && !p98.small_icons)
        strip = make_strip(back);

    HMENU programs = icon_menu(16), docs = icon_menu(16), settings = icon_menu(16), m = icon_menu(size);
    for (int g = 0; g < pm_ngroups; g++) {
        HMENU gm = group_menu[g] = icon_menu(16);
        AppendMenu(gm, MF_STRING | MF_GRAYED, 0, "(Empty)");
        menu_text(pm_groups[g].name, t, sizeof(t));
        add(programs, MF_POPUP, (UINT)gm, t, p98_own_icon(ICO_PROGRAMS));
    }
    AppendMenu(programs, MF_SEPARATOR, 0, NULL);
    if (is_there("WINFILE.EXE"))
        add(programs, 0, IDM_WINFILE, "&File Manager", p98_own_icon(ICO_FOLDER));
    add(programs, 0, IDM_COMPUTER, "M&y Computer", p98_own_icon(ICO_COMPUTER));

    int ndocs = 0;
    for (; ndocs < MAXDOCS && doc_get(ndocs, t, sizeof(t)); ndocs++) {
        char name[40];
        menu_text(p98_name_of(t), name, sizeof(name));
        add(docs, 0, (UINT)(IDM_DOC + ndocs), name, p98_own_icon(ICO_DOCUMENT));
    }
    if (!ndocs)
        AppendMenu(docs, MF_STRING | MF_GRAYED, 0, "(Empty)");

    add(settings, 0, IDM_CONTROL, "&Control Panel", p98_own_icon(ICO_SETTINGS));
    add(settings, 0, IDM_PRINTERS, "&Printers", 0);
    AppendMenu(settings, MF_SEPARATOR, 0, NULL);
    add(settings, 0, IDM_TASKBAR, "&Taskbar && Start Menu...", p98_own_icon(ICO_TASKBAR));
    add(settings, 0, IDM_GROUPS, "Program &Groups...", p98_own_icon(ICO_PROGRAMS));

    if (!p98.small_icons)
        SetMenuLookN(m, size, strip, back);
    add(m, MF_POPUP, (UINT)programs, "&Programs", p98_own_icon(ICO_PROGRAMS));
    add(m, MF_POPUP, (UINT)docs, "&Documents", p98_own_icon(ICO_DOCS));
    add(m, MF_POPUP, (UINT)settings, "&Settings", p98_own_icon(ICO_SETTINGS));
    add(m, 0, IDM_HELP, "&Help", p98_own_icon(ICO_HELP));
    add(m, 0, IDM_RUN, "&Run...", p98_own_icon(ICO_RUN));
    AppendMenu(m, MF_SEPARATOR, 0, NULL);
    add(m, 0, IDM_SHUTDOWN, "Sh&ut Down...", p98_own_icon(ICO_SHUTDOWN));

    int id = TrackPopupMenu(m, TPM_LEFTBUTTON | TPM_RETURNCMD | align, x, y, 0, p98.bar, NULL);
    memset(group_menu, 0, sizeof(group_menu));
    DestroyMenu(m);
    return id;
}

void p98_start_command(int id)
{
    char t[100];
    HWND owner = p98.desk ? p98.desk : p98.bar, was = GetActiveWindow();
    if (id >= IDM_ITEM && id < IDM_ITEM + MAXGROUPS * MAXITEMS) {
        int g = (id - IDM_ITEM) / MAXITEMS, i = (id - IDM_ITEM) % MAXITEMS;
        if (g < pm_ngroups && i < pm_groups[g].n) {
            char cmd[80];               /* it can change the groups as it starts */
            lstrcpy(cmd, pm_groups[g].it[i].cmd);
            p98_run(owner, cmd);
        }
        return;
    }
    if (id >= IDM_DOC && id < IDM_DOC + MAXDOCS) {
        if (doc_get(id - IDM_DOC, t, sizeof(t)))
            p98_run(owner, t);
        return;
    }
    switch (id) {
    case IDM_HELP:     pm_run(owner, "WINHELP.EXE", 0); break;
    case IDM_RUN:      p98_run_dialog(owner); break;
    case IDM_SHUTDOWN: p98_shut_down(owner); break;
    case IDM_CONTROL:  p98_control(owner, ""); break;
    case IDM_PRINTERS: p98_control(owner, "Printers"); break;
    case IDM_TASKBAR:  p98_bar_properties(owner); break;
    case IDM_GROUPS:   p98_open_folder(FOLD_PROGRAMS, ""); break;
    case IDM_WINFILE:  pm_run(owner, "WINFILE.EXE", 0); break;
    case IDM_COMPUTER: p98_open_folder(FOLD_COMPUTER, ""); break;
    }
    /* a dialog is over: back to the window there was */
    p98_back_to(was, owner);
}

/* ---------------------------------------------------------------- Run */

#define IDC_CMD     100
#define IDC_BROWSE  101

#define PUSH (BS_PUSHBUTTON | WS_TABSTOP | WS_VISIBLE)

static const DLGTEMPLATE_N run_tpl = {
    WS_POPUP | WS_CAPTION | WS_SYSMENU | DS_MODALFRAME, 7, 10, 60, 220, 72, NULL, NULL, "Run", 8, "MS Sans Serif"
};
static const DLGITEM_N run_items[] = {
    { 8, 8, 16, 16, 102, SS_ICON | WS_VISIBLE, "STATIC", "" },
    { 34, 8, 178, 18, -1, SS_LEFT | WS_VISIBLE, "STATIC",
      "Type the name of a program, folder or document, and it will be opened for you." },
    { 8, 34, 24, 10, -1, SS_LEFT | WS_VISIBLE, "STATIC", "&Open:" },
    { 34, 32, 178, 12, IDC_CMD, ES_LEFT | ES_AUTOHSCROLL | WS_BORDER | WS_TABSTOP | WS_VISIBLE, "EDIT", "" },
    { 58, 53, 48, 13, IDOK, BS_DEFPUSHBUTTON | WS_TABSTOP | WS_VISIBLE, "BUTTON", "OK" },
    { 111, 53, 48, 13, IDCANCEL, PUSH, "BUTTON", "Cancel" },
    { 164, 53, 48, 13, IDC_BROWSE, PUSH, "BUTTON", "&Browse..." },
};

static char run_cmd[128];

static void browse(HWND dlg)
{
    static const char filter[] = "Programs\0*.EXE;*.COM;*.BAT\0All Files\0*.*\0";
    char name[128] = "";
    OPENFILENAME o;
    memset(&o, 0, sizeof(o));
    o.lStructSize = sizeof(o);
    o.hwndOwner = dlg;
    o.hInstance = p98.inst;
    o.lpstrFilter = filter;
    o.nFilterIndex = 1;
    o.lpstrFile = name;
    o.nMaxFile = sizeof(name);
    o.lpstrTitle = "Browse";
    o.Flags = OFN_HIDEREADONLY | OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST;
    if (GetOpenFileName(&o))
        SetDlgItemText(dlg, IDC_CMD, name);
}

static BOOL CALLBACK RunProc(HWND dlg, UINT msg, WPARAM wp, LPARAM lp)
{
    if (msg == WM_INITDIALOG) {
        SendDlgItemMessage(dlg, 102, STM_SETICON, p98_own_icon(ICO_RUN), 0);
        SetDlgItemText(dlg, IDC_CMD, run_cmd);
        SendDlgItemMessage(dlg, IDC_CMD, EM_LIMITTEXT, sizeof(run_cmd) - 1, 0);
        EnableWindow(GetDlgItem(dlg, IDOK), run_cmd[0] != 0);
        /* beside the Start button, as Windows 95's */
        RECT w, r;
        SystemParametersInfo(SPI_GETWORKAREA, 0, &w, 0);
        GetWindowRect(dlg, &r);
        SetWindowPos(dlg, 0, p98.edge == ABE_RIGHT ? w.right - (r.right - r.left) - 8 : w.left + 8,
                     p98.edge == ABE_BOTTOM ? w.bottom - (r.bottom - r.top) - 8 : w.top + 8, 0, 0,
                     SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
        return TRUE;
    }
    if (msg != WM_COMMAND)
        return FALSE;
    switch (wp) {
    case IDC_CMD:
        if (HIWORD(lp) == EN_CHANGE)
            EnableWindow(GetDlgItem(dlg, IDOK), GetWindowTextLength(GetDlgItem(dlg, IDC_CMD)) != 0);
        return TRUE;
    case IDC_BROWSE:
        browse(dlg);
        return TRUE;
    case IDOK:
        GetDlgItemText(dlg, IDC_CMD, run_cmd, sizeof(run_cmd));
        /* fall through */
    case IDCANCEL:
        EndDialog(dlg, (int)wp);
        return TRUE;
    }
    return FALSE;
}

void p98_run_dialog(HWND owner)
{
    static int open;
    if (open)
        return;
    open = 1;
    HWND was = GetActiveWindow();
    GetPrivateProfileString("Run", "Last", "", run_cmd, sizeof(run_cmd), P98_INI);
    int id = DialogBoxIndirectN(p98.inst, &run_tpl, run_items, owner, RunProc);
    open = 0;
    if (id != IDOK || !run_cmd[0]) {
        p98_back_to(was, owner);
        return;
    }
    WritePrivateProfileString("Run", "Last", run_cmd, P98_INI);
    p98_run(owner, run_cmd);
}

/* ---------------------------------------------------------------- Shut Down */

#define IDC_DOS     100
#define IDC_WINDOWS 101
#define IDC_REBOOT  102

static const DLGTEMPLATE_N down_tpl = {
    WS_POPUP | WS_CAPTION | WS_SYSMENU | DS_MODALFRAME, 7, 60, 50, 184, 88, NULL, NULL,
    "Shut Down Windows", 8, "MS Sans Serif"
};
static const DLGITEM_N down_items[] = {
    { 10, 10, 16, 16, 103, SS_ICON | WS_VISIBLE, "STATIC", "" },
    { 38, 10, 140, 10, -1, SS_LEFT | WS_VISIBLE, "STATIC", "Are you sure you want to:" },
    { 38, 24, 140, 10, IDC_DOS, BS_AUTORADIOBUTTON | WS_GROUP | WS_TABSTOP | WS_VISIBLE, "BUTTON",
      "&Exit to MS-DOS?" },
    { 38, 36, 140, 10, IDC_WINDOWS, BS_AUTORADIOBUTTON | WS_VISIBLE, "BUTTON", "Restart &Windows?" },
    { 38, 48, 140, 10, IDC_REBOOT, BS_AUTORADIOBUTTON | WS_VISIBLE, "BUTTON", "&Restart the computer?" },
    { 78, 68, 48, 13, IDOK, BS_DEFPUSHBUTTON | WS_GROUP | WS_TABSTOP | WS_VISIBLE, "BUTTON", "&Yes" },
    { 130, 68, 48, 13, IDCANCEL, PUSH, "BUTTON", "&No" },
};

/* The windows are asked while the question is still there (as progman.c's);
 * one of them may say no */
static BOOL CALLBACK DownProc(HWND dlg, UINT msg, WPARAM wp, LPARAM lp)
{
    static int what = IDC_DOS;
    (void)lp;
    if (msg == WM_INITDIALOG) {
        SendDlgItemMessage(dlg, 103, STM_SETICON, p98_own_icon(ICO_SHUTDOWN), 0);
        CheckRadioButton(dlg, IDC_DOS, IDC_REBOOT, what);
        p98_center(dlg);
        return TRUE;
    }
    if (msg != WM_COMMAND)
        return FALSE;
    if (wp == IDCANCEL) {
        EndDialog(dlg, IDCANCEL);
    } else if (wp == IDOK) {
        what = IsDlgButtonChecked(dlg, IDC_WINDOWS) ? IDC_WINDOWS :
               IsDlgButtonChecked(dlg, IDC_REBOOT) ? IDC_REBOOT : IDC_DOS;
        EndDialog(dlg, ExitWindows(what == IDC_WINDOWS ? EW_RESTARTWINDOWS :
                                   what == IDC_REBOOT ? EW_REBOOTSYSTEM : 0, 0) ? IDOK : IDCANCEL);
    } else {
        return FALSE;
    }
    return TRUE;
}

void p98_shut_down(HWND owner)
{
    static int open;
    if (open)
        return;
    open = 1;
    DialogBoxIndirectN(p98.inst, &down_tpl, down_items, owner, DownProc);
    open = 0;
}
