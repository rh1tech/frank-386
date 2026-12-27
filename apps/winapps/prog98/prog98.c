/*
 * prog98.c - PROG98.EXE, a shell in the style of Windows 95 and 98, instead
 * of the Program Manager: SYSTEM.INI [boot] shell=prog98.exe. The desktop
 * with its icons is here; the taskbar with the Start menu and the icons
 * beside the clock in p98bar.c and p98menu.c, the folder windows (My
 * Computer) in p98fold.c, what is done with files and the Recycle Bin in
 * p98file.c, the shortcuts' files (.LNK) in p98link.c.
 *
 * It has WINN draw the windows and the controls as Windows 95 does
 * (SetLookN), unless PROG98.INI says otherwise.
 *
 * The Start menu's Programs are the Program Manager's groups (PROGMAN.INI,
 * ../progman/pmgroup.c), and the desktop's window is of the class Progman
 * and a DDE server as the Program Manager's: setup programs make their
 * groups here too. The group Startup is run at the start.
 *
 * PROG98.INI:
 *
 *   [Settings]
 *   Look=95                (31: windows and controls as in Windows 3.1)
 *   OnTop=1 AutoHide=0 Clock=1 Volume=1 SmallIcons=0     (Taskbar Properties)
 *   Edge=3 Rows=1 Width=84 (the taskbar at the left 0, the top 1, the right 2,
 *                          the bottom 3; its rows of buttons, its width at the sides)
 *   View=0                 (folders: 0 large icons, 1 small, 2 details)
 *   RecycleMax=10          (the Recycle Bin's part of a hard disk, percent; 0: none)
 *   [Desktop]
 *   Item1=My Computer,::computer
 *   Pos1=0 0               (its place in the room the taskbar leaves, pixels)
 *   [Documents]
 *   Doc1=C:\README.TXT     (the last one opened first)
 *   [Run]
 *   Last=NOTEPAD.EXE
 *
 * PROG98 started while a taskbar is there opens a folder window of that
 * shell: "PROG98.EXE C:\WINN", without a directory My Computer. Started
 * from another shell (the Program Manager) it is a taskbar with a Start
 * menu for that session, without a desktop of its own; its menu closes it.
 * "PROG98.EXE FILE.LNK" opens the shortcut under any shell.
 *
 * Copyright (c) 2026 murm386 contributors. MIT License.
 */
#include <string.h>
#include "windows.h"
#include "prog98.h"

p98_state p98;

/* ---------------------------------------------------------------- PROG98.INI, programs */

static int setting(const char *key, int def)
{
    return (int)GetPrivateProfileInt("Settings", key, def, P98_INI);
}

static void save_setting(const char *key, int v)
{
    char val[16];
    wsprintf(val, "%d", v);
    WritePrivateProfileString("Settings", key, val, P98_INI);
}

void p98_save_settings(void)
{
    save_setting("OnTop", p98.on_top);
    save_setting("AutoHide", p98.auto_hide);
    save_setting("Clock", p98.clock);
    save_setting("Volume", p98.volume);
    save_setting("SmallIcons", p98.small_icons);
    save_setting("Edge", p98.edge);
    save_setting("Rows", p98.rows);
    save_setting("Width", p98.width);
    save_setting("RecycleMax", p98.bin_percent);
}

void p98_run(HWND owner, const char *cmd)
{
    char path[160];
    while (*cmd == ' ')
        cmd++;
    if (!lstrcmpi(cmd, "::computer")) {
        p98_open_folder(FOLD_COMPUTER, "");
        return;
    }
    if (!lstrcmpi(cmd, "::programs")) {
        p98_open_folder(FOLD_PROGRAMS, "");
        return;
    }
    if (!lstrcmpi(cmd, "::recycled")) {
        p98_open_folder(FOLD_BIN, "");
        return;
    }
    if (p98_is_link(cmd)) {
        p98_link_run(owner, cmd, NULL);
        return;
    }
    if (p98_is_directory(cmd) || (lstrlen(cmd) == 2 && cmd[1] == ':')) {
        p98_open_folder(FOLD_DIR, cmd);
        return;
    }
    if (!pm_run(owner, cmd, 0))
        return;
    /* a document (the whole of it a file, not a program): one of the last */
    const char *name = p98_name_of(cmd);
    if (!strchr(cmd, ' ') && strchr(name, '.') && !p98_is_program(name)) {
        pm_program_path(cmd, path, sizeof(path));
        p98_doc_opened(path);
    }
}

void p98_control(HWND owner, const char *applet)
{
    char cmd[48];
    wsprintf(cmd, "CONTROL.EXE %s", applet);
    pm_run(owner, cmd, 0);
}

void p98_center(HWND dlg)
{
    RECT r, w;
    GetWindowRect(dlg, &r);
    SystemParametersInfo(SPI_GETWORKAREA, 0, &w, 0);
    SetWindowPos(dlg, 0, (w.left + w.right - (r.right - r.left)) / 2,
                 (w.top + w.bottom - (r.bottom - r.top)) / 2, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
}

/* ---------------------------------------------------------------- an icon and its name */

int p98_cell_h(void) { return 38 + 2 * p98.line_h + 4; }

void p98_draw_cell(HDC dc, const RECT *cell, HICON icon, int link, const char *name, int selected,
                   int focus, COLORREF ink, COLORREF back)
{
    DrawIcon(dc, (cell->left + cell->right - 32) / 2, cell->top + 2, icon);
    if (link)
        DrawIcon(dc, (cell->left + cell->right - 32) / 2, cell->top + 2, p98_own_icon(ICO_ARROW));
    RECT t = { cell->left + 2, cell->top + 37, cell->right - 2, cell->top + 37 + 2 * p98.line_h };
    RECT m = t;
    DrawText(dc, name, -1, &m, DT_CALCRECT | DT_WORDBREAK | DT_NOPREFIX);
    int w = m.right - m.left;
    if (w > t.right - t.left)
        w = t.right - t.left;
    RECT b = { (t.left + t.right - w) / 2 - 1, t.top, 0, m.bottom < t.bottom ? m.bottom : t.bottom };
    b.right = b.left + w + 2;
    if (selected) {
        FillRect(dc, &b, (HBRUSH)((focus ? COLOR_HIGHLIGHT : COLOR_BTNFACE) + 1));
        ink = GetSysColor(focus ? COLOR_HIGHLIGHTTEXT : COLOR_BTNTEXT);
    } else if (back != (COLORREF)-1) {
        HBRUSH br = CreateSolidBrush(back);
        FillRect(dc, &b, br);
        DeleteObject(br);
    }
    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, ink);
    DrawText(dc, name, -1, &t, DT_CENTER | DT_WORDBREAK | DT_NOPREFIX);
}

/* ---------------------------------------------------------------- the desktop's icons */

#define MAXDESK 32

typedef struct {
    pm_item it;
    int     x, y;                   /* its cell's corner */
    int     sel;
} desk_icon;

static desk_icon icons[MAXDESK];
static int nicons, caret = -1;
static int mark = -1;               /* what is dragged would go to it */
static RECT room;                   /* the work area their places are in */

static HICON icon_of(desk_icon *d)
{
    const char *cmd = d->it.cmd;
    if (!lstrcmpi(cmd, "::computer"))
        return p98_own_icon(ICO_COMPUTER);
    if (!lstrcmpi(cmd, "::programs"))
        return p98_own_icon(ICO_PROGRAMS);
    if (!lstrcmpi(cmd, "::recycled"))
        return p98_own_icon(p98_bin_full(0) ? ICO_BIN_FULL : ICO_BIN);
    int n = lstrlen(cmd);
    if (n && cmd[n - 1] == '\\')
        return p98_own_icon(ICO_FOLDER);
    char path[160];
    pm_program_path(cmd, path, sizeof(path));
    if (!p98_is_program(path))
        return p98_own_icon(ICO_DOCUMENT);
    return pm_item_icon(&d->it);
}

static void cell_of(const desk_icon *d, RECT *r)
{
    SetRect(r, d->x, d->y, d->x + CELL_W, d->y + p98_cell_h());
}

static void redraw(int i)
{
    RECT r;
    if (i < 0 || i >= nicons)
        return;
    cell_of(&icons[i], &r);
    InvalidateRect(p98.desk, &r, FALSE);
}

/* the i-th place of the grid, columns from the left */
static void grid_place(int i, int *x, int *y)
{
    RECT w;
    SystemParametersInfo(SPI_GETWORKAREA, 0, &w, 0);
    int rows = (w.bottom - w.top) / p98_cell_h();
    if (rows < 1)
        rows = 1;
    *x = w.left + (i / rows) * CELL_W;
    *y = w.top + 2 + (i % rows) * p98_cell_h();
}

/* a free one for an icon */
static void find_place(desk_icon *d)
{
    for (int i = 0; i < 4 * MAXDESK; i++) {
        RECT a, b, x;
        int taken = 0;
        grid_place(i, &d->x, &d->y);
        cell_of(d, &a);
        InflateRect(&a, -8, -8);
        for (int k = 0; k < nicons && !taken; k++) {
            cell_of(&icons[k], &b);
            taken = &icons[k] != d && icons[k].x >= 0 && IntersectRect(&x, &a, &b);
        }
        if (!taken)
            return;
    }
}

static void desk_save(void)
{
    char key[16], val[128];
    WritePrivateProfileString("Desktop", NULL, NULL, P98_INI);
    for (int i = 0; i < nicons; i++) {
        wsprintf(key, "Item%d", i + 1);
        wsprintf(val, "%s,%s", icons[i].it.desc, icons[i].it.cmd);
        WritePrivateProfileString("Desktop", key, val, P98_INI);
        wsprintf(key, "Pos%d", i + 1);
        wsprintf(val, "%d %d", icons[i].x - room.left, icons[i].y - room.top);
        WritePrivateProfileString("Desktop", key, val, P98_INI);
    }
}

/* without its place: a free one */
static desk_icon *desk_new(const char *desc, const char *cmd)
{
    if (nicons >= MAXDESK)
        return NULL;
    desk_icon *d = &icons[nicons];
    memset(d, 0, sizeof(*d));
    lstrcpyn(d->it.desc, desc, sizeof(d->it.desc));
    for (char *p = d->it.desc; *p; p++)
        if (*p == ',')
            *p = ' ';                   /* the INI file's */
    lstrcpyn(d->it.cmd, cmd, sizeof(d->it.cmd));
    d->x = d->y = -1;
    nicons++;
    return d;
}

BOOL p98_desk_add(const char *desc, const char *cmd) { return p98_desk_add_at(desc, cmd, -1, -1); }

/* the icon with its middle at x, y, if there is room (x < 0: a free place) */
BOOL p98_desk_add_at(const char *desc, const char *cmd, int x, int y)
{
    if (p98.addon) {
        MessageBox(p98.bar, "The desktop is the other shell's.", P98_TITLE, MB_OK | MB_ICONINFORMATION);
        return FALSE;
    }
    desk_icon *d = lstrlen(cmd) < (int)sizeof(icons[0].it.cmd) ? desk_new(desc, cmd) : NULL;
    if (!d) {
        MessageBox(p98.desk, nicons < MAXDESK ? "The shortcut cannot be made: its path is too long." :
                   "There are too many icons on the desktop.", P98_TITLE, MB_OK | MB_ICONEXCLAMATION);
        return FALSE;
    }
    int free_there = x >= 0;
    if (free_there) {
        RECT a, b, c;
        d->x = max(room.left, min(x - CELL_W / 2, room.right - CELL_W));
        d->y = max(room.top, min(y - 18, room.bottom - p98_cell_h()));
        cell_of(d, &a);
        InflateRect(&a, -8, -8);
        for (int i = 0; i < nicons - 1 && free_there; i++) {
            cell_of(&icons[i], &b);
            free_there = !IntersectRect(&c, &a, &b);
        }
    }
    if (!free_there)
        find_place(d);
    desk_save();
    redraw(nicons - 1);
    return TRUE;
}

static int in_windows_dir(const char *file)
{
    char path[160];
    OFSTRUCT of;
    pm_program_path(file, path, sizeof(path));
    return OpenFile(path, &of, OF_EXIST) != HFILE_ERROR;
}

static void desk_load(void)
{
    char key[16], val[128];
    SystemParametersInfo(SPI_GETWORKAREA, 0, &room, 0);
    for (int i = 0; i < MAXDESK; i++) {
        wsprintf(key, "Item%d", i + 1);
        if (!GetPrivateProfileString("Desktop", key, "", val, sizeof(val), P98_INI))
            break;
        char *cmd = val;
        while (*cmd && *cmd != ',')
            cmd++;
        if (*cmd)
            *cmd++ = 0;
        desk_icon *d = desk_new(val, cmd);
        int v[2];
        wsprintf(key, "Pos%d", i + 1);
        GetPrivateProfileString("Desktop", key, "", val, sizeof(val), P98_INI);
        if (pm_numbers(val, v, 2) == 2 && v[0] >= 0 && v[1] >= 0 &&
            v[0] < room.right - room.left - CELL_W / 2 && v[1] < room.bottom - room.top - p98_cell_h() / 2) {
            d->x = room.left + v[0];
            d->y = room.top + v[1];
        }
    }
    if (!nicons) {                      /* the first start */
        desk_new("My Computer", "::computer");
        if (in_windows_dir("WINFILE.EXE"))
            desk_new("File Manager", "WINFILE.EXE");
        if (in_windows_dir("NOTEPAD.EXE"))
            desk_new("Notepad", "NOTEPAD.EXE");
    }
    int bin = 0;
    for (int i = 0; i < nicons; i++)
        bin = bin || !lstrcmpi(icons[i].it.cmd, "::recycled");
    if (!bin)                           /* the only way to it */
        desk_new("Recycle Bin", "::recycled");
    for (int i = 0; i < nicons; i++)
        if (icons[i].x < 0)
            find_place(&icons[i]);
}

void p98_work_changed(void)
{
    RECT was = room;
    if (!p98.desk || IsRectEmpty(&was))
        return;                         /* not yet read */
    SystemParametersInfo(SPI_GETWORKAREA, 0, &room, 0);
    if (EqualRect(&was, &room))
        return;
    for (int i = 0; i < nicons; i++) {
        icons[i].x += room.left - was.left;
        icons[i].y += room.top - was.top;
    }
    for (int i = 0; i < nicons; i++)    /* one that is under the taskbar now */
        if (icons[i].x > room.right - CELL_W / 2 || icons[i].y > room.bottom - p98_cell_h() / 2)
            find_place(&icons[i]);
    InvalidateRect(p98.desk, NULL, FALSE);
}

/* ---------------------------------------------------------------- the desktop: what the mouse and the menus do */

#define IDM_OPEN     101
#define IDM_DELETE   102
#define IDM_RENAME   103
#define IDM_PROPS    104
#define IDM_ARRANGE  105
#define IDM_LINEUP   106
#define IDM_REFRESH  107
#define IDM_SHORTCUT 108
#define IDM_DISPLAY  109
#define IDM_RUN      110
#define IDM_EMPTY    111
#define IDM_PASTE    112

static int hit(int x, int y)
{
    POINT p = { x, y };
    for (int i = nicons - 1; i >= 0; i--) {
        RECT r;
        cell_of(&icons[i], &r);
        r.left += 6;
        r.right -= 6;
        if (PtInRect(&r, p))
            return i;
    }
    return -1;
}

static void select_only(int i)
{
    for (int k = 0; k < nicons; k++)
        if (icons[k].sel != (k == i)) {
            icons[k].sel = k == i;
            redraw(k);
        }
    if (i >= 0)
        caret = i;
}

static int selected(void)
{
    if (caret >= 0 && caret < nicons && icons[caret].sel)
        return caret;
    for (int i = 0; i < nicons; i++)
        if (icons[i].sel)
            return i;
    return -1;
}

static void arrange(void)
{
    for (int i = 0; i < nicons; i++)
        grid_place(i, &icons[i].x, &icons[i].y);
    desk_save();
    InvalidateRect(p98.desk, NULL, FALSE);
}

/* every icon to the nearest place of the grid */
static void line_up(void)
{
    int ch = p98_cell_h();
    for (int i = 0; i < nicons; i++) {
        desk_icon *d = &icons[i];
        RECT a, b, x;
        d->x = room.left + (d->x - room.left + CELL_W / 2) / CELL_W * CELL_W;
        d->y = room.top + 2 + (d->y - room.top - 2 + ch / 2) / ch * ch;
        cell_of(d, &a);
        for (int k = 0; k < i; k++) {
            cell_of(&icons[k], &b);
            if (IntersectRect(&x, &a, &b)) {
                find_place(d);
                break;
            }
        }
    }
    desk_save();
    InvalidateRect(p98.desk, NULL, FALSE);
}

/* the icons selected; PROG98's own ones stay */
static void remove_selected(void)
{
    for (int i = nicons - 1; i >= 0; i--)
        if (icons[i].sel && icons[i].it.cmd[0] != ':') {
            redraw(i);
            pm_forget_icon(&icons[i].it);
            memmove(&icons[i], &icons[i + 1], sizeof(icons[0]) * (size_t)(nicons - i - 1));
            nicons--;
        }
    caret = -1;
    desk_save();
}

static void delete_icons(void)
{
    int n = 0, which = -1;
    for (int i = 0; i < nicons; i++)
        if (icons[i].sel && icons[i].it.cmd[0] != ':') {
            n++;
            which = i;
        }
    if (!n)
        return;
    char msg[100];
    if (n == 1)
        wsprintf(msg, "Are you sure you want to delete the shortcut '%s'?", icons[which].it.desc);
    else
        wsprintf(msg, "Are you sure you want to delete these %d shortcuts?", n);
    if (MessageBox(p98.desk, msg, "Confirm Delete", MB_YESNO | MB_ICONQUESTION) != IDYES)
        return;
    remove_selected();
}

static void command(int id)
{
    int i = selected();
    switch (id) {
    case IDM_OPEN: {
        char cmds[4][80];               /* they can change the icons as they start */
        int n = 0;
        for (int k = 0; k < nicons && n < 4; k++)
            if (icons[k].sel)
                lstrcpyn(cmds[n++], icons[k].it.cmd, sizeof(cmds[0]));
        for (int k = 0; k < n; k++)
            p98_run(p98.desk, cmds[k]);
        break;
    }
    case IDM_DELETE:
        delete_icons();
        break;
    case IDM_RENAME:
        if (i >= 0 && p98_ask_name(p98.desk, "Rename", "&New name:", icons[i].it.desc, sizeof(icons[i].it.desc))) {
            for (char *p = icons[i].it.desc; *p; p++)
                if (*p == ',')
                    *p = ' ';
            desk_save();
            redraw(i);
        }
        break;
    case IDM_PROPS:
        if (i < 0)
            break;
        if (!lstrcmpi(icons[i].it.cmd, "::recycled"))
            p98_bin_properties(p98.desk);
        else if (icons[i].it.cmd[0] == ':')
            p98_control(p98.desk, "System");
        else if (pm_edit_item(p98.desk, &icons[i].it)) {
            desk_save();
            redraw(i);
        }
        break;
    case IDM_ARRANGE:
        arrange();
        break;
    case IDM_LINEUP:
        line_up();
        break;
    case IDM_REFRESH:
        p98_bin_full(1);
        InvalidateRect(p98.desk, NULL, FALSE);
        break;
    case IDM_EMPTY:
        p98_empty_bin(p98.desk);
        break;
    case IDM_PASTE:
        p98_paste_links(p98.desk, NULL, -1, -1);
        break;
    case IDM_SHORTCUT: {
        pm_item it = { "", "", 0, 0 };
        if (pm_edit_item(p98.desk, &it))
            p98_desk_add(it.desc, it.cmd);
        break;
    }
    case IDM_DISPLAY:
        p98_control(p98.desk, "Desktop");
        break;
    case IDM_RUN:
        p98_run_dialog(p98.desk);
        break;
    }
}

static void context_menu(int x, int y)
{
    HMENU m = CreatePopupMenu(), sub;
    int i = selected();
    if (i >= 0) {
        int own = icons[i].it.cmd[0] == ':';
        AppendMenu(m, MF_STRING, IDM_OPEN, "&Open");
        if (!lstrcmpi(icons[i].it.cmd, "::recycled"))
            AppendMenu(m, p98_bin_full(1) ? MF_STRING : MF_STRING | MF_GRAYED, IDM_EMPTY, "Empty Recycle &Bin");
        AppendMenu(m, MF_SEPARATOR, 0, NULL);
        AppendMenu(m, own ? MF_STRING | MF_GRAYED : MF_STRING, IDM_DELETE, "&Delete");
        AppendMenu(m, MF_STRING, IDM_RENAME, "Rena&me...");
        AppendMenu(m, MF_SEPARATOR, 0, NULL);
        AppendMenu(m, MF_STRING, IDM_PROPS, "P&roperties");
        SetMenuDefaultItem(m, IDM_OPEN, FALSE);
    } else {
        sub = CreatePopupMenu();
        AppendMenu(sub, MF_STRING, IDM_SHORTCUT, "&Shortcut...");
        AppendMenu(m, MF_STRING, IDM_ARRANGE, "Arrange &Icons");
        AppendMenu(m, MF_STRING, IDM_LINEUP, "Lin&e up Icons");
        AppendMenu(m, MF_STRING, IDM_REFRESH, "R&efresh");
        AppendMenu(m, MF_SEPARATOR, 0, NULL);
        AppendMenu(m, p98_clip_there() ? MF_STRING : MF_STRING | MF_GRAYED, IDM_PASTE, "Paste &Shortcut");
        AppendMenu(m, MF_SEPARATOR, 0, NULL);
        AppendMenu(m, MF_STRING, IDM_RUN, "&Run...");
        AppendMenu(m, MF_POPUP, (UINT)sub, "Ne&w");
        AppendMenu(m, MF_SEPARATOR, 0, NULL);
        AppendMenu(m, MF_STRING, IDM_DISPLAY, "P&roperties");
    }
    int id = TrackPopupMenu(m, TPM_RIGHTBUTTON | TPM_RETURNCMD, x, y, 0, p98.desk, NULL);
    DestroyMenu(m);
    if (id)
        command(id);
}

/* dragging: the selected icons, or a frame around those to be selected */
static struct {
    int   on;                           /* 1 pressed on an icon, 2 the icons follow, 3 a frame */
    POINT from, at;
    pm_item  item;                      /* the one pressed on, for the other windows */
    p98_drag d;
} drag;

/* where on the desktop something is dropped: an icon that takes it */
void p98_desk_target(p98_drop *t)
{
    const int home = drag.on == 2;
    int i = hit(t->x, t->y);
    t->kind = home ? DROP_HERE : DROP_DESK;
    t->item = -1;
    if (i < 0 || (home && icons[i].sel))
        return;
    const char *cmd = icons[i].it.cmd;
    char path[160];
    const int n = lstrlen(cmd);
    if (!lstrcmpi(cmd, "::recycled")) {
        t->kind = DROP_BIN;
    } else if (n && cmd[n - 1] == '\\') {
        t->kind = DROP_DIR;
        lstrcpyn(t->path, cmd, sizeof(t->path));
        AnsiUpper(t->path);
    } else {
        pm_program_path(cmd, path, sizeof(path));
        if (cmd[0] == ':' || (!p98_is_program(path) && !p98_is_link(cmd)))
            return;
        t->kind = DROP_RUN;
        lstrcpyn(t->path, cmd, sizeof(t->path));
    }
    t->item = i;
}

void p98_desk_mark(int i)
{
    if (i == mark)
        return;
    redraw(mark);
    mark = i;
    redraw(mark);
}

/* the Recycle Bin has its other icon */
void p98_desk_changed(void)
{
    for (int i = 0; i < nicons; i++)
        if (!lstrcmpi(icons[i].it.cmd, "::recycled"))
            redraw(i);
}

static void drag_shape(void)
{
    HDC dc = GetDC(p98.desk);
    if (drag.on == 2) {
        for (int i = 0; i < nicons; i++)
            if (icons[i].sel) {
                RECT r;
                cell_of(&icons[i], &r);
                OffsetRect(&r, drag.at.x - drag.from.x, drag.at.y - drag.from.y);
                InflateRect(&r, -10, -2);
                DrawFocusRect(dc, &r);
            }
    } else if (drag.on == 3) {
        RECT r = { min(drag.from.x, drag.at.x), min(drag.from.y, drag.at.y),
                   max(drag.from.x, drag.at.x), max(drag.from.y, drag.at.y) };
        if (!IsRectEmpty(&r))
            DrawFocusRect(dc, &r);
    }
    ReleaseDC(p98.desk, dc);
}

static void drag_end(void)
{
    int was = drag.on;
    if (was >= 2)
        drag_shape();
    if (was == 2 && p98_drag_drop(p98.desk, &drag.d) != DROP_HERE)
        was = 0;                        /* gone to another window, or to an icon */
    drag.on = 0;
    if (was == 2) {
        int dx = drag.at.x - drag.from.x, dy = drag.at.y - drag.from.y;
        RECT w;
        SystemParametersInfo(SPI_GETWORKAREA, 0, &w, 0);
        for (int i = 0; i < nicons; i++)
            if (icons[i].sel) {
                redraw(i);
                icons[i].x = max(w.left, min(icons[i].x + dx, w.right - CELL_W));
                icons[i].y = max(w.top, min(icons[i].y + dy, w.bottom - p98_cell_h()));
                redraw(i);
            }
        desk_save();
    } else if (was == 3) {
        RECT r = { min(drag.from.x, drag.at.x), min(drag.from.y, drag.at.y),
                   max(drag.from.x, drag.at.x), max(drag.from.y, drag.at.y) };
        for (int i = 0; i < nicons; i++) {
            RECT c, x;
            cell_of(&icons[i], &c);
            InflateRect(&c, -16, -8);
            if (!icons[i].sel && IntersectRect(&x, &c, &r)) {
                icons[i].sel = 1;
                caret = i;
                redraw(i);
            }
        }
    }
}

static void button_down(int x, int y, int ctrl)
{
    int i = hit(x, y);
    if (i >= 0 && ctrl) {
        icons[i].sel = !icons[i].sel;
        caret = i;
        redraw(i);
        return;
    }
    if (i < 0) {
        if (!ctrl)
            select_only(-1);
        drag.on = 3;
    } else {
        if (!icons[i].sel)
            select_only(i);
        caret = i;
        drag.on = 1;
        drag.item = icons[i].it;
        drag.item.icon = 0;
        memset(&drag.d, 0, sizeof(drag.d));
        drag.d.item = &drag.item;
        drag.d.remove = icons[i].it.cmd[0] == ':' ? NULL : remove_selected;
    }
    drag.from.x = drag.at.x = x;
    drag.from.y = drag.at.y = y;
    SetCapture(p98.desk);
}

/* the nearest icon in the arrow's direction */
static void key_move(int vk)
{
    int best = -1, best_d = 0, from = selected();
    if (from < 0) {
        select_only(nicons ? 0 : -1);
        return;
    }
    for (int i = 0; i < nicons; i++) {
        int dx = icons[i].x - icons[from].x, dy = icons[i].y - icons[from].y;
        int along = vk == VK_LEFT ? -dx : vk == VK_RIGHT ? dx : vk == VK_UP ? -dy : dy;
        int across = vk == VK_LEFT || vk == VK_RIGHT ? dy : dx;
        if (across < 0)
            across = -across;
        int d = along + 3 * across;
        if (i != from && along > 0 && (best < 0 || d < best_d)) {
            best = i;
            best_d = d;
        }
    }
    if (best >= 0)
        select_only(best);
}

static void desk_paint(HWND h)
{
    PAINTSTRUCT ps;
    HDC dc = BeginPaint(h, &ps);
    int focus = GetFocus() == h;
    PaintDesktop(dc);
    SelectObject(dc, GetStockObject(ANSI_VAR_FONT));
    COLORREF back = GetSysColor(COLOR_BACKGROUND);
    int light = GetRValue(back) * 3 + GetGValue(back) * 6 + GetBValue(back) > 1500;
    for (int i = 0; i < nicons; i++) {
        RECT r, x;
        cell_of(&icons[i], &r);
        if (IntersectRect(&x, &r, &ps.rcPaint))
            p98_draw_cell(dc, &r, icon_of(&icons[i]), icons[i].it.cmd[0] != ':', icons[i].it.desc,
                          icons[i].sel || i == mark, focus || i == mark,
                          light ? RGB(0, 0, 0) : RGB(255, 255, 255), back);
    }
    EndPaint(h, &ps);
}

/* Clock, by its name, a path or a shortcut */
static int is_clock(const char *cmd)
{
    char t[P98_PATH + 130];
    int n = 0;
    if (!p98_is_link(cmd))
        lstrcpyn(t, cmd, sizeof(t));
    else if (!p98_link_command(cmd, t, sizeof(t)))
        return 0;                       /* p98_link_run tells of it */
    while (t[n] && t[n] != ' ')
        n++;
    t[n] = 0;
    cmd = p98_name_of(t);
    return !lstrcmpi(cmd, "CLOCK.EXE") || !lstrcmpi(cmd, "CLOCK");
}

/* The Startup group is the Program Manager's too: its Clock is not started
 * while the taskbar shows the time */
static void run_startup_item(const char *cmd)
{
    if (p98.clock && is_clock(cmd))
        return;
    if (p98_is_link(cmd))
        p98_link_run(p98.desk, cmd, NULL);
    else
        pm_run(p98.desk, cmd, 1);
}

static int drag_key(WPARAM vk)
{
    if (drag.on != 2)
        return 0;
    if (vk == VK_ESCAPE) {
        drag_shape();
        drag.on = 0;
        p98_drag_end();
        ReleaseCapture();
    } else if (vk == VK_CONTROL || vk == VK_SHIFT) {
        p98_drag_over(&drag.d);
    }
    return 1;
}

static LRESULT CALLBACK DeskProc(HWND h, UINT msg, WPARAM wp, LPARAM lp)
{
    int x = (short)LOWORD(lp), y = (short)HIWORD(lp);
    if (pm_dde_is(msg))
        return pm_dde_message(h, msg, wp, lp);
    switch (msg) {
    case WM_ERASEBKGND:
        return 1;
    case WM_PAINT:
        desk_paint(h);
        return 0;
    case WM_SYSCOLORCHANGE:
        InvalidateRect(h, NULL, FALSE);
        return 0;
    case WM_SETTINGCHANGE:              /* another program's bar at an edge */
        if (wp == SPI_SETWORKAREA)
            p98_work_changed();
        return 0;
    case WM_SETFOCUS:
    case WM_KILLFOCUS:
        for (int i = 0; i < nicons; i++)
            if (icons[i].sel)
                redraw(i);
        return 0;
    case WM_LBUTTONDOWN:
        button_down(x, y, (wp & MK_CONTROL) != 0);
        return 0;
    case WM_MOUSEMOVE:
        if (!drag.on || GetCapture() != h)
            return 0;
        if (drag.on == 1) {
            int dx = x - drag.from.x, dy = y - drag.from.y;
            if (dx * dx + dy * dy < 16)
                return 0;
            drag.on = 2;
        } else {
            drag_shape();
        }
        drag.at.x = x;
        drag.at.y = y;
        if (drag.on == 2) {
            p98_drag_over(&drag.d);
            UpdateWindow(h);            /* the frames are over the icons as they are now */
        }
        drag_shape();
        return 0;
    case WM_LBUTTONUP:
        if (drag.on) {
            int click = drag.on == 1;
            ReleaseCapture();
            drag_end();
            if (click)
                select_only(caret);
        }
        return 0;
    case WM_LBUTTONDBLCLK: {
        int i = hit(x, y);
        if (i >= 0) {
            select_only(i);
            command(IDM_OPEN);
        }
        return 0;
    }
    case WM_RBUTTONDOWN: {
        int i = hit(x, y);
        if (i < 0 || !icons[i].sel)
            select_only(i);
        if (i >= 0)
            caret = i;
        return 0;
    }
    case WM_RBUTTONUP:
        context_menu(x, y);
        return 0;
    case WM_KEYUP:
        drag_key(wp);
        return 0;
    case WM_KEYDOWN:
        if (drag_key(wp))
            return 0;
        switch (wp) {
        case 'V':
            if (GetKeyState(VK_CONTROL) < 0)
                command(IDM_PASTE);
            break;
        case VK_LEFT: case VK_RIGHT: case VK_UP: case VK_DOWN: key_move((int)wp); break;
        case VK_RETURN: command(IDM_OPEN); break;
        case VK_DELETE: command(IDM_DELETE); break;
        case VK_F2:     command(IDM_RENAME); break;
        case VK_F5:     command(IDM_REFRESH); break;
        case VK_HOME:   select_only(nicons ? 0 : -1); break;
        case VK_END:    select_only(nicons - 1); break;
        case VK_APPS: {
            int i = selected();
            context_menu(i >= 0 ? icons[i].x + CELL_W / 2 : 0, i >= 0 ? icons[i].y + 20 : 0);
            break;
        }
        }
        return 0;
    case WM_SYSKEYDOWN:
        if (wp == VK_F10 && GetKeyState(VK_SHIFT) < 0) {
            SendMessage(h, WM_KEYDOWN, VK_APPS, 0);
            return 0;
        }
        if (wp == VK_RETURN) {
            command(IDM_PROPS);
            return 0;
        }
        break;
    case WM_CLOSE:                      /* Alt+F4 on the desktop */
        p98_shut_down(h);
        return 0;
    case WM_SYSCOMMAND:
        if ((wp & 0xFFF0) == SC_CLOSE) {
            p98_shut_down(h);
            return 0;
        }
        break;
    case WM_P98_STARTUP:
        pm_run_startup(run_startup_item);
        return 0;
    case WM_QUERYENDSESSION:
        return TRUE;
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProc(h, msg, wp, lp);
}

/* ---------------------------------------------------------------- the groups' shell, the start */

static int  group_open(int g) { (void)g; p98_groups_changed(); return 1; }
static void group_close(HWND h) { (void)h; p98_groups_changed(); }
static void group_items(pm_group *gr) { (void)gr; p98_groups_changed(); }

/* [ShowGroup] and [CreateGroup] of a setup program */
static void group_show(int g, int cmd)
{
    if (cmd != SW_MINIMIZE && cmd != SW_SHOWMINIMIZED && cmd != SW_SHOWMINNOACTIVE && cmd != SW_HIDE)
        p98_open_folder(FOLD_GROUP, pm_groups[g].name);
}

static const pm_shell shell = { P98_TITLE, group_open, group_close, group_show, group_items, NULL };

void p98_end(void)
{
    DestroyWindow(p98.bar);
    PostQuitMessage(0);
}

static BOOL desk_create(void)
{
    WNDCLASS wc;
    memset(&wc, 0, sizeof(wc));
    wc.style = CS_DBLCLKS;
    wc.lpfnWndProc = DeskProc;
    wc.hInstance = p98.inst;
    wc.hIcon = p98_own_icon(ICO_PROG98);
    wc.hCursor = LoadCursor(0, IDC_ARROW);
    wc.lpszClassName = "Progman";       /* setup programs look for it, its title */
    if (!RegisterClass(&wc))
        return FALSE;
    p98.desk = CreateWindowEx(WS_EX_TOOLWINDOW, "Progman", "Program Manager", WS_POPUP | WS_CLIPCHILDREN,
                              0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN),
                              0, 0, p98.inst, NULL);
    return p98.desk && SetShellWindow(p98.desk);
}

int PASCAL WinMain(HINSTANCE inst, HINSTANCE prev, LPSTR cmd, int show)
{
    char link[P98_PATH + 130];
    (void)prev; (void)show;
    while (cmd && *cmd == ' ')
        cmd++;
    HWND there = FindWindow("Shell_TrayWnd", NULL);
    if (cmd && p98_is_link(cmd) && !strchr(cmd, ':')) {     /* from this one's directory */
        GetCurrentDirectoryN(link, P98_PATH);
        if (cmd[0] == '\\')
            link[2] = 0;
        else if (link[lstrlen(link) - 1] != '\\')
            lstrcat(link, "\\");
        lstrcat(link, cmd);
        cmd = link;
    }
    if (there) {                        /* a folder for the PROG98 that runs */
        SendMessage(there, WM_P98_OPEN, 0, (LPARAM)(intptr_t)(cmd ? cmd : ""));
        return 0;
    }
    p98.inst = inst;
    if (cmd && p98_is_link(cmd)) {      /* only that is asked for */
        pm_init(&shell, inst);
        p98_link_run(0, cmd, NULL);
        return 0;
    }
    p98.addon = FindWindow("Progman", NULL) != 0;
    p98.look = setting("Look", 95);
    p98.on_top = setting("OnTop", 1) != 0;
    p98.auto_hide = setting("AutoHide", 0) != 0;
    p98.clock = setting("Clock", 1) != 0;
    p98.volume = setting("Volume", 1) != 0;
    p98.small_icons = setting("SmallIcons", 0) != 0;
    p98.edge = setting("Edge", ABE_BOTTOM) & 3;
    p98.rows = setting("Rows", 1);
    p98.width = setting("Width", 84);
    p98.bin_percent = max(0, min(setting("RecycleMax", 10), 100));
    if (p98.look >= 95)
        SetLookN(95);

    HDC dc = GetDC(0);
    TEXTMETRIC tm;
    HGDIOBJ was = SelectObject(dc, GetStockObject(ANSI_VAR_FONT));
    GetTextMetrics(dc, &tm);
    SelectObject(dc, was);
    ReleaseDC(0, dc);
    p98.line_h = tm.tmHeight;
    p98.char_w = tm.tmAveCharWidth;

    pm_init(&shell, inst);
    pm_load();
    if (!pm_ngroups)
        pm_make_main();
    if (!p98_folder_init() || (!p98.addon && !desk_create()) || !p98_bar_create())
        return 1;
    if (!p98.addon) {
        desk_load();                    /* its icons in the area the taskbar leaves */
        ShowWindow(p98.desk, SW_SHOWNOACTIVATE);
        SetActiveWindow(p98.desk);
        UpdateWindow(p98.desk);
        pm_dde_start();
        PostMessage(p98.desk, WM_P98_STARTUP, 0, 0);
    }
    if (cmd && *cmd)
        p98_run(p98.desk, cmd);

    MSG m;
    while (GetMessage(&m, 0, 0, 0)) {
        TranslateMessage(&m);
        DispatchMessage(&m);
    }
    if (!p98.addon)
        pm_dde_stop();
    return (int)m.wParam;
}
