/*
 * p98fold.c - PROG98's folder windows: My Computer (the drives), a
 * directory, the program groups and a group's items (PROGMAN.INI's, edited
 * here). A window goes from folder to folder; Backspace or the button Up
 * goes back up.
 *
 * Copying and moving files is the File Manager's: File, Explore.
 *
 * Copyright (c) 2026 murm386 contributors. MIT License.
 */
#include <string.h>
#include "windows.h"
#include "prog98.h"

#define MAXFILES    512
#define MAXICONS    48              /* programs' own icons a window reads */
#define MAXPATH     96
#define TOOL_H      26
#define BOX_UP_W    26

#define IDM_OPEN     101
#define IDM_EXPLORE  102
#define IDM_NEWDIR   103
#define IDM_NEWITEM  104
#define IDM_NEWGROUP 105
#define IDM_SHORTCUT 106
#define IDM_DELETE   107
#define IDM_RENAME   108
#define IDM_PROPS    109
#define IDM_CLOSE    110
#define IDM_LARGE    120
#define IDM_SMALL    121
#define IDM_DETAILS  122
#define IDM_BYNAME   130            /* + the column */
#define IDM_BYSIZE   131
#define IDM_BYTYPE   132
#define IDM_BYDATE   133
#define IDM_REFRESH  140
#define IDM_UP       141
#define IDM_SELALL   142
#define IDM_ABOUT    143

enum { T_DRIVE, T_CONTROL, T_PRINTERS, T_PROGRAMS, T_GROUP, T_ITEM, T_DIR, T_PROGRAM, T_FILE };

typedef struct {
    char  name[32];                 /* a file's as DOS has it */
    BYTE  type, attr, sel;
    BYTE  icon_read;
    WORD  date, time;
    DWORD size;                     /* a file's; a drive's, a group's or an item's number */
    HICON icon;                     /* its own, read */
} fold_item;

typedef struct fold_win {
    struct fold_win *next;
    HWND  h;
    int   kind;
    char  path[MAXPATH];            /* a directory's, with its '\'; a group's name */
    fold_item *it;
    int   n;
    int   view, sort;
    int   caret;
    int   cols, cw, ch, scroll, doc_h;
    int   icons;                    /* read already */
    int   up_down;                  /* the button Up is held */
} fold_win;

static fold_win *windows_;
static int last_view = -1;

/* ---------------------------------------------------------------- names */

const char *p98_name_of(const char *path)
{
    const char *b = path;
    for (const char *p = path; *p; p++)
        if ((*p == '\\' || *p == '/' || *p == ':') && p[1])
            b = p + 1;
    return b;
}

static const char *extension(const char *file)
{
    const char *dot = "";
    for (const char *p = p98_name_of(file); *p && *p != ' '; p++)
        if (*p == '.')
            dot = p + 1;
    return dot;
}

BOOL p98_is_program(const char *file)
{
    static const char *const ext[] = { "EXE", "COM", "BAT", "PIF", "EZ" };
    const char *e = extension(file);
    for (unsigned i = 0; i < sizeof(ext) / sizeof(ext[0]); i++)
        if (!lstrcmpi(e, ext[i]))
            return TRUE;
    return FALSE;
}

/* "WINHELP.EXE" -> "Winhelp.exe": how Windows 95 shows DOS' names */
static void show_name(const fold_item *it, char *out, int size)
{
    lstrcpyn(out, it->name, size);
    if (it->type >= T_DIR && out[0])
        AnsiLower(out + 1);
}

/* zeroed memory; the handle is kept in front of the block */
static void *galloc(DWORD n)
{
    HGLOBAL g = GlobalAlloc(GMEM_FIXED | GMEM_ZEROINIT, n + 8);
    BYTE *p = g ? (BYTE *)GlobalLock(g) : NULL;
    if (!p)
        return NULL;
    *(HGLOBAL *)p = g;
    return p + 8;
}

static void gfree(void *p)
{
    if (p) {
        HGLOBAL g = *(HGLOBAL *)((BYTE *)p - 8);
        GlobalUnlock(g);
        GlobalFree(g);
    }
}

static int message(fold_win *f, const char *text, UINT how)
{
    return MessageBox(f->h, text, P98_TITLE, how);
}

/* ---------------------------------------------------------------- what a folder has */

static void drop_items(fold_win *f)
{
    for (int i = 0; i < f->n; i++)
        if (f->it[i].icon)
            DestroyIcon(f->it[i].icon);
    gfree(f->it);
    f->it = NULL;
    f->n = f->icons = 0;
    f->caret = -1;
}

static int before(const fold_item *a, const fold_item *b, int sort)
{
    if ((a->type == T_DIR) != (b->type == T_DIR))
        return a->type == T_DIR;
    int d = 0;
    if (sort == IDM_BYSIZE)
        d = a->size < b->size ? -1 : a->size > b->size;
    else if (sort == IDM_BYTYPE)
        d = lstrcmpi(extension(a->name), extension(b->name));
    else if (sort == IDM_BYDATE)
        d = a->date != b->date ? (a->date > b->date ? -1 : 1) : a->time > b->time ? -1 : a->time < b->time;
    return d ? d < 0 : lstrcmpi(a->name, b->name) < 0;
}

static void sort_items(fold_win *f)
{
    if (f->kind != FOLD_DIR)
        return;
    for (int gap = f->n / 2; gap > 0; gap /= 2)
        for (int i = gap; i < f->n; i++) {
            fold_item t = f->it[i];
            int j = i;
            while (j >= gap && before(&t, &f->it[j - gap], f->sort)) {
                f->it[j] = f->it[j - gap];
                j -= gap;
            }
            f->it[j] = t;
        }
}

static void put(fold_win *f, int type, const char *name, DWORD number)
{
    fold_item *it = &f->it[f->n++];
    it->type = (BYTE)type;
    it->size = number;
    lstrcpyn(it->name, name, sizeof(it->name));
}

static int read_directory(fold_win *f)
{
    char spec[MAXPATH + 4];
    WINFIND_N *e = (WINFIND_N *)galloc(sizeof(WINFIND_N) * MAXFILES);
    if (!e)
        return 0;
    wsprintf(spec, "%s*.*", f->path);
    int n = WinFindFilesN(spec, 0x37, e, MAXFILES);
    f->it = (fold_item *)galloc(sizeof(fold_item) * (DWORD)max(n, 1));
    for (int i = 0; f->it && i < n; i++) {
        if (e[i].name[0] == '.')
            continue;
        put(f, (e[i].attr & 0x10) ? T_DIR : p98_is_program(e[i].name) ? T_PROGRAM : T_FILE, e[i].name, e[i].size);
        fold_item *it = &f->it[f->n - 1];
        it->attr = e[i].attr;
        it->date = e[i].date;
        it->time = e[i].time;
    }
    gfree(e);
    sort_items(f);
    return f->it != NULL;
}

static int group_of(const fold_win *f) { return f->kind == FOLD_GROUP ? pm_group_named(f->path) : -1; }

static void read_items(fold_win *f)
{
    char t[80];
    drop_items(f);
    if (f->kind == FOLD_DIR) {
        HCURSOR was = SetCursor(LoadCursor(0, IDC_WAIT));
        if (!read_directory(f))
            message(f, "There is not enough memory to show this folder.", MB_OK | MB_ICONEXCLAMATION);
        SetCursor(was);
    } else if (f->kind == FOLD_COMPUTER) {
        f->it = (fold_item *)galloc(sizeof(fold_item) * (26 + 3));
        for (int d = 0; f->it && d < 26; d++) {
            UINT type = GetDriveType(d);
            if (type != DRIVE_REMOVABLE && type != DRIVE_FIXED && type != DRIVE_REMOTE)
                continue;
            wsprintf(t, type == DRIVE_REMOVABLE ? "Floppy (%c:)" : type == DRIVE_REMOTE ? "Host (%c:)" : "Disk (%c:)",
                     'A' + d);
            put(f, T_DRIVE, t, (DWORD)d);
        }
        if (f->it) {
            put(f, T_CONTROL, "Control Panel", 0);
            put(f, T_PRINTERS, "Printers", 0);
            put(f, T_PROGRAMS, "Program Groups", 0);
        }
    } else if (f->kind == FOLD_PROGRAMS) {
        f->it = (fold_item *)galloc(sizeof(fold_item) * MAXGROUPS);
        for (int g = 0; f->it && g < pm_ngroups; g++)
            put(f, T_GROUP, pm_groups[g].name, (DWORD)g);
    } else {
        int g = group_of(f);
        f->it = (fold_item *)galloc(sizeof(fold_item) * MAXITEMS);
        for (int i = 0; f->it && g >= 0 && i < pm_groups[g].n; i++)
            put(f, T_ITEM, pm_groups[g].it[i].desc, (DWORD)i);
    }
}

static int own_icon_of(const fold_item *it)
{
    switch (it->type) {
    case T_DRIVE:    return GetDriveType((int)it->size) == DRIVE_REMOVABLE ? ICO_FLOPPY : ICO_DRIVE;
    case T_CONTROL:  return ICO_SETTINGS;
    case T_PRINTERS: return ICO_DOCS;
    case T_PROGRAMS:
    case T_GROUP:    return ICO_PROGRAMS;
    case T_DIR:      return ICO_FOLDER;
    case T_FILE:     return ICO_DOCUMENT;
    default:         return ICO_PROGRAM;
    }
}

static HICON icon_of(fold_win *f, fold_item *it)
{
    if (it->type == T_ITEM) {
        int g = group_of(f);
        if (g >= 0 && (int)it->size < pm_groups[g].n)
            return pm_item_icon(&pm_groups[g].it[it->size]);
    }
    return it->icon ? it->icon : p98_own_icon(own_icon_of(it));
}

static void type_name(const fold_item *it, char *out, int size)
{
    static const char *const names[] = { "Local Disk", "System Folder", "System Folder", "System Folder",
                                         "Program Group", "Shortcut", "File Folder", "Application" };
    char t[24];
    const char *e = extension(it->name);
    if (it->type < T_FILE)
        lstrcpyn(t, it->type == T_DRIVE && GetDriveType((int)it->size) == DRIVE_REMOVABLE ? "Floppy Disk" :
                 names[it->type], sizeof(t));
    else if (*e)
        wsprintf(t, "%s File", e);
    else
        lstrcpy(t, "File");
    lstrcpyn(out, t, size);
}

/* 1234567 -> "1,206KB" */
static void kilobytes(DWORD bytes, char *out)
{
    DWORD kb = bytes / 1024 + (bytes % 1024 != 0);
    if (kb >= 1000)
        wsprintf(out, "%lu,%03luKB", (unsigned long)(kb / 1000), (unsigned long)(kb % 1000));
    else
        wsprintf(out, "%luKB", (unsigned long)kb);
}

static void megabytes(DWORD bytes, char *out)
{
    DWORD mb10 = bytes / 104858;                    /* tenths */
    if (mb10 >= 10240)
        wsprintf(out, "%lu.%02luGB", (unsigned long)(mb10 / 10240), (unsigned long)(mb10 % 10240 * 100 / 10240));
    else if (mb10 >= 10)
        wsprintf(out, "%lu.%luMB", (unsigned long)(mb10 / 10), (unsigned long)(mb10 % 10));
    else
        kilobytes(bytes, out);
}

static void when(const fold_item *it, char *out)
{
    out[0] = 0;
    if (it->date)
        wsprintf(out, "%02d/%02d/%02d %02d:%02d", (it->date >> 5) & 15, it->date & 31,
                 (80 + (it->date >> 9)) % 100, it->time >> 11, (it->time >> 5) & 63);
}

/* ---------------------------------------------------------------- places */

static const int columns[4] = { 142, 58, 104, 118 };     /* Name, Size, Type, Modified */

static int status_h(void) { return p98.line_h + 6; }

/* where the items are: under the tools, over the status */
static void body(fold_win *f, RECT *r)
{
    GetClientRect(f->h, r);
    r->top = TOOL_H + (f->view == 2 ? p98.line_h + 6 : 0);
    r->bottom -= status_h();
    if (r->bottom < r->top)
        r->bottom = r->top;
}

static void layout(fold_win *f)
{
    RECT r;
    body(f, &r);
    /* room for a name of DOS under an icon */
    f->cw = f->view == 0 ? (f->kind == FOLD_DIR ? max(CELL_W, 12 * p98.char_w + 6) : CELL_W) :
            f->view == 1 ? 18 * p98.char_w : max(r.right, 422);
    f->ch = f->view == 0 ? p98_cell_h() : max(p98.line_h + 3, 18);
    f->cols = f->view == 2 ? 1 : max(1, (r.right - 4) / f->cw);
    f->doc_h = (f->n + f->cols - 1) / f->cols * f->ch + 4;
    int top = max(0, f->doc_h - (r.bottom - r.top));
    if (f->scroll > top)
        f->scroll = top;
    SetScrollRange(f->h, SB_VERT, 0, top, FALSE);
    SetScrollPos(f->h, SB_VERT, f->scroll, TRUE);
}

static void item_rect(fold_win *f, int i, RECT *r)
{
    RECT b;
    body(f, &b);
    int x = 2 + (i % f->cols) * f->cw, y = b.top + 2 + (i / f->cols) * f->ch - f->scroll;
    SetRect(r, x, y, x + f->cw, y + f->ch);
}

static void redraw(fold_win *f, int i)
{
    RECT r, b, x;
    if (i < 0 || i >= f->n)
        return;
    item_rect(f, i, &r);
    body(f, &b);
    if (IntersectRect(&x, &r, &b))
        InvalidateRect(f->h, &x, FALSE);
}

static void redraw_status(fold_win *f)
{
    RECT r;
    GetClientRect(f->h, &r);
    r.top = r.bottom - status_h();
    InvalidateRect(f->h, &r, FALSE);
}

static void scroll_to(fold_win *f, int y)
{
    RECT b;
    body(f, &b);
    y = max(0, min(y, f->doc_h - (b.bottom - b.top)));
    if (y == f->scroll)
        return;
    f->scroll = y;
    SetScrollPos(f->h, SB_VERT, y, TRUE);
    InvalidateRect(f->h, &b, FALSE);
}

static int selected(const fold_win *f);

static void set_title(fold_win *f)
{
    char t[MAXPATH];
    int ico = f->kind == FOLD_COMPUTER ? ICO_COMPUTER : f->kind == FOLD_DIR ? ICO_FOLDER : ICO_PROGRAMS;
    lstrcpy(t, f->kind == FOLD_COMPUTER ? "My Computer" : f->kind == FOLD_PROGRAMS ? "Program Groups" : f->path);
    int n = lstrlen(t);
    if (f->kind == FOLD_DIR && n > 3)
        t[n - 1] = 0;
    SendMessage(f->h, WM_SETICON, ICON_BIG, (LPARAM)p98_own_icon(ico));
    SendMessage(f->h, WM_SETICON, ICON_SMALL, (LPARAM)p98_own_icon(ico));
    SetWindowText(f->h, t);
}

/* read again; the item chosen stays so, or the one of that name is */
static void refresh_at(fold_win *f, const char *name)
{
    char was[32] = "";
    int i = selected(f);
    if (name || i >= 0)
        lstrcpyn(was, name ? name : f->it[i].name, sizeof(was));
    read_items(f);
    for (i = 0; was[0] && i < f->n; i++)
        if (!lstrcmpi(f->it[i].name, was)) {
            f->it[i].sel = 1;
            f->caret = i;
            break;
        }
    layout(f);
    InvalidateRect(f->h, NULL, FALSE);
}

static void refresh(fold_win *f) { refresh_at(f, NULL); }

/* a folder's path as a window has it: a directory's in capitals, with a
 * '\\' at its end; 0: its diskette is not in the drive */
static int folder_path(HWND owner, int kind, const char *path, char *p)
{
    char msg[80];
    DWORD free_b, total;
    lstrcpyn(p, path, MAXPATH - 1);
    if (kind != FOLD_DIR)
        return 1;
    int n = lstrlen(p);
    if (n && p[n - 1] != '\\')
        lstrcat(p, "\\");
    AnsiUpper(p);
    if (p[1] == ':' && GetDriveType(p[0] - 'A') == DRIVE_REMOVABLE &&
        !GetDiskFreeSpaceN(p[0] - 'A', &free_b, &total)) {
        wsprintf(msg, "%c:\\ is not accessible.\n\nThe device is not ready.", p[0]);
        MessageBox(owner, msg, P98_TITLE, MB_OK | MB_ICONSTOP);
        return 0;
    }
    return 1;
}

/* the window shows another folder */
static void go(fold_win *f, int kind, const char *path)
{
    char p[MAXPATH];
    if (!folder_path(f->h, kind, path, p))
        return;
    f->kind = kind;
    lstrcpy(f->path, p);
    f->scroll = 0;
    set_title(f);
    read_items(f);
    layout(f);
    InvalidateRect(f->h, NULL, FALSE);
}

static void select_range(fold_win *f, int from, int to, int caret);
static void see(fold_win *f, int i);

static void go_up(fold_win *f)
{
    char p[MAXPATH];
    lstrcpy(p, f->path);
    int n = lstrlen(p);
    if (f->kind == FOLD_GROUP) {
        go(f, FOLD_PROGRAMS, "");
    } else if (f->kind == FOLD_PROGRAMS || (f->kind == FOLD_DIR && n <= 3)) {
        go(f, FOLD_COMPUTER, "");
    } else if (f->kind == FOLD_DIR) {
        for (n--; n > 0 && p[n - 1] != '\\';)
            n--;
        char was[16];
        lstrcpyn(was, p + n, sizeof(was));
        if (was[0])
            was[lstrlen(was) - 1] = 0;
        p[n] = 0;
        go(f, FOLD_DIR, p);
        for (int i = 0; i < f->n; i++)      /* the one it came from */
            if (!lstrcmpi(f->it[i].name, was)) {
                select_range(f, i, i, i);
                see(f, i);
                break;
            }
    }
}

/* ---------------------------------------------------------------- the items chosen */

static int count_sel(const fold_win *f)
{
    int n = 0;
    for (int i = 0; i < f->n; i++)
        n += f->it[i].sel;
    return n;
}

static int selected(const fold_win *f)
{
    if (f->caret >= 0 && f->caret < f->n && f->it[f->caret].sel)
        return f->caret;
    for (int i = 0; i < f->n; i++)
        if (f->it[i].sel)
            return i;
    return -1;
}

static void select_range(fold_win *f, int from, int to, int caret)
{
    for (int i = 0; i < f->n; i++) {
        int on = i >= min(from, to) && i <= max(from, to) && from >= 0;
        if (f->it[i].sel != on) {
            f->it[i].sel = (BYTE)on;
            redraw(f, i);
        }
    }
    f->caret = caret;
    redraw_status(f);
}

static void see(fold_win *f, int i)
{
    RECT r, b;
    item_rect(f, i, &r);
    body(f, &b);
    if (r.top < b.top)
        scroll_to(f, f->scroll + r.top - b.top - 2);
    else if (r.bottom > b.bottom)
        scroll_to(f, f->scroll + r.bottom - b.bottom + 2);
}

static int hit(fold_win *f, int x, int y)
{
    POINT p = { x, y };
    RECT b, r;
    body(f, &b);
    if (!PtInRect(&b, p))
        return -1;
    for (int i = 0; i < f->n; i++) {
        item_rect(f, i, &r);
        if (f->view == 2)
            r.right = r.left + columns[0];
        else
            r.right -= 4;
        if (PtInRect(&r, p))
            return i;
    }
    return -1;
}

static void full_path(const fold_win *f, const fold_item *it, char *out)
{
    wsprintf(out, "%s%s", f->path, it->name);
}

static void open_item(fold_win *f, int i)
{
    char t[MAXPATH + 16];
    if (i < 0 || i >= f->n)
        return;
    fold_item it = f->it[i];            /* the window may go elsewhere */
    switch (it.type) {
    case T_DRIVE:
        wsprintf(t, "%c:\\", 'A' + (int)it.size);
        go(f, FOLD_DIR, t);
        break;
    case T_DIR:
        if (lstrlen(f->path) + lstrlen(it.name) + 2 >= MAXPATH)
            break;
        full_path(f, &it, t);
        go(f, FOLD_DIR, t);
        break;
    case T_CONTROL:  p98_control(f->h, ""); break;
    case T_PRINTERS: p98_control(f->h, "Printers"); break;
    case T_PROGRAMS: go(f, FOLD_PROGRAMS, ""); break;
    case T_GROUP:    go(f, FOLD_GROUP, it.name); break;
    case T_ITEM: {
        int g = group_of(f);
        if (g >= 0 && (int)it.size < pm_groups[g].n) {
            lstrcpyn(t, pm_groups[g].it[it.size].cmd, sizeof(t));
            p98_run(f->h, t);
        }
        break;
    }
    default:
        full_path(f, &it, t);
        p98_run(f->h, t);
    }
}

/* a directory with all it has; path without '\' at its end */
static int delete_tree(char *path, int depth)
{
    int len = lstrlen(path), ok = 1;
    if (depth > 12 || len + 16 >= MAXPATH + 16)
        return 0;
    WINFIND_N *e = (WINFIND_N *)galloc(sizeof(WINFIND_N) * 32);
    if (!e)
        return 0;
    while (ok) {
        lstrcat(path, "\\*.*");
        int n = WinFindFilesN(path, 0x37, e, 32), done = 0;
        path[len] = 0;
        for (int i = 0; ok && i < n; i++) {
            if (e[i].name[0] == '.')
                continue;
            wsprintf(path + len, "\\%s", e[i].name);
            ok = (e[i].attr & 0x10) ? delete_tree(path, depth + 1) : DeleteFileN(path);
            path[len] = 0;
            done = 1;
        }
        if (!done)
            break;
    }
    gfree(e);
    return ok && RemoveDirectoryN(path);
}

static void delete_items(fold_win *f)
{
    char msg[160], path[MAXPATH + 16];
    HWND h = f->h;
    int n = count_sel(f), i = selected(f);
    if (i < 0)
        return;
    if (f->kind == FOLD_COMPUTER)
        return;
    const char *what = f->it[i].type == T_DIR ? "the folder '%s' and all its contents?" :
                       f->it[i].type == T_GROUP ? "the group '%s'?" : f->it[i].type == T_ITEM ? "the shortcut '%s'?" :
                       "'%s'?";
    lstrcpy(msg, "Are you sure you want to delete ");
    if (n == 1)
        wsprintf(msg + lstrlen(msg), what, f->it[i].name);
    else
        wsprintf(msg + lstrlen(msg), "these %d items?", n);
    if (MessageBox(h, msg, n == 1 ? "Confirm Delete" : "Confirm Multiple Delete",
                   MB_YESNO | MB_ICONQUESTION) != IDYES || !IsWindow(h))
        return;
    if (f->kind == FOLD_DIR) {
        HCURSOR was = SetCursor(LoadCursor(0, IDC_WAIT));
        for (i = 0; i < f->n; i++) {
            fold_item *it = &f->it[i];
            if (!it->sel)
                continue;
            full_path(f, it, path);
            if (!(it->type == T_DIR ? delete_tree(path, 0) : DeleteFileN(path))) {
                wsprintf(msg, "Cannot delete %s: access is denied.", it->name);
                message(f, msg, MB_OK | MB_ICONSTOP);
                break;
            }
        }
        SetCursor(was);
        if (IsWindow(h))                /* Windows can end while a message is there */
            refresh(f);
        return;
    }
    /* from the last one: the numbers of those before stay */
    int g = group_of(f), group[MAXITEMS], k = 0;
    for (i = 0; i < f->n && k < MAXITEMS; i++)
        if (f->it[i].sel)
            group[k++] = (int)f->it[i].size;
    int groups = f->kind == FOLD_PROGRAMS;
    while (k-- > 0)
        if (groups)
            pm_delete_group(group[k]);
        else if (g >= 0)
            pm_remove_item(&pm_groups[g], group[k]);
}

/* names of DOS: eight characters, a dot, three */
static int good_name(const char *s)
{
    int n = 0, dot = -1;
    for (; s[n]; n++) {
        if (strchr(" \\/:*?\"<>|,;+=[]", s[n]))
            return 0;
        if (s[n] == '.') {
            if (dot >= 0 || !n)
                return 0;
            dot = n;
        }
    }
    return n && (dot < 0 ? n <= 8 : dot <= 8 && n - dot - 1 <= 3);
}

static int bad_name(fold_win *f, const char *name)
{
    if (good_name(name))
        return 0;
    message(f, "A file name here has up to eight characters, then a dot and up to three more.\n"
            "It cannot have a space or any of \\ / : * ? \" < > | , ; + = [ ].", MB_OK | MB_ICONEXCLAMATION);
    return 1;
}

static void rename_item(fold_win *f)
{
    char name[32], from[MAXPATH + 16], to[MAXPATH + 16];
    HWND h = f->h;
    int i = selected(f), g = group_of(f);
    if (i < 0 || f->kind == FOLD_COMPUTER)
        return;
    lstrcpy(name, f->it[i].name);
    if (!p98_ask_name(h, "Rename", "&New name:", name, f->kind == FOLD_DIR ? 13 : 32) || !name[0] ||
        !IsWindow(h) || i >= f->n)
        return;
    if (f->kind == FOLD_DIR) {
        if (bad_name(f, name))
            return;
        AnsiUpper(name);
        full_path(f, &f->it[i], from);
        wsprintf(to, "%s%s", f->path, name);
        if (!MoveFileN(from, to))
            message(f, "It cannot be renamed: there is a file with this name, or access is denied.",
                    MB_OK | MB_ICONSTOP);
        if (IsWindow(h))
            refresh_at(f, name);
    } else if (f->kind == FOLD_PROGRAMS) {
        if (pm_group_named(name) >= 0) {
            message(f, "There is a group with this name.", MB_OK | MB_ICONEXCLAMATION);
            return;
        }
        lstrcpyn(pm_groups[f->it[i].size].name, name, sizeof(pm_groups[0].name));
        lstrcpyn(f->it[i].name, name, sizeof(f->it[i].name));
        pm_save();
        p98_groups_changed();
    } else if (g >= 0) {
        lstrcpyn(pm_groups[g].it[f->it[i].size].desc, name, sizeof(pm_groups[0].it[0].desc));
        lstrcpyn(f->it[i].name, name, sizeof(f->it[i].name));
        pm_items_changed(&pm_groups[g]);
    }
}

static void new_folder(fold_win *f)
{
    char name[16] = "NEWFOLD", path[MAXPATH + 16];
    HWND h = f->h;
    if (!p98_ask_name(h, "New Folder", "&Name:", name, 13) || !name[0] || !IsWindow(h) || bad_name(f, name))
        return;
    AnsiUpper(name);
    wsprintf(path, "%s%s", f->path, name);
    if (!CreateDirectoryN(path))
        message(f, "The folder cannot be made: the name is there, or the disk is write-protected.",
                MB_OK | MB_ICONSTOP);
    if (IsWindow(h))
        refresh_at(f, name);
}

/* a shortcut of the item chosen on the desktop */
static void make_shortcut(fold_win *f)
{
    char cmd[MAXPATH + 16], name[40];
    int i = selected(f), g = group_of(f);
    if (i < 0)
        return;
    fold_item *it = &f->it[i];
    show_name(it, name, sizeof(name));
    if (it->type == T_DRIVE)
        wsprintf(cmd, "%c:\\", 'A' + (int)it->size);
    else if (it->type == T_PROGRAMS)
        lstrcpy(cmd, "::programs");
    else if (it->type == T_CONTROL)
        lstrcpy(cmd, "CONTROL.EXE");
    else if (it->type == T_PRINTERS)
        lstrcpy(cmd, "CONTROL.EXE Printers");
    else if (it->type == T_ITEM && g >= 0)
        lstrcpy(cmd, pm_groups[g].it[it->size].cmd);
    else if (it->type >= T_DIR) {
        full_path(f, it, cmd);
        if (it->type == T_DIR)
            lstrcat(cmd, "\\");
        else
            GetAppInfoN(cmd, name, 32);         /* a program's own name for itself */
    } else
        return;
    if (lstrlen(cmd) < 80)
        p98_desk_add(name, cmd);
}

/* ---------------------------------------------------------------- Properties */

#define IDC_READONLY 110
#define IDC_HIDDEN   111
#define IDC_ARCHIVE  112

static const DLGTEMPLATE_N props_tpl = {
    WS_POPUP | WS_CAPTION | WS_SYSMENU | DS_MODALFRAME, 15, 40, 30, 190, 130, NULL, NULL, "Properties", 8,
    "MS Sans Serif"
};
#define TEXT (SS_LEFT | SS_NOPREFIX | WS_VISIBLE)
#define CHECK (BS_AUTOCHECKBOX | WS_TABSTOP | WS_VISIBLE)
static const DLGITEM_N props_items[] = {
    { 8, 8, 16, 16, 100, SS_ICON | WS_VISIBLE, "STATIC", "" },
    { 36, 12, 148, 10, 101, TEXT, "STATIC", "" },
    { 8, 32, 40, 10, 102, TEXT, "STATIC", "Type:" },
    { 52, 32, 132, 10, 103, TEXT, "STATIC", "" },
    { 8, 44, 40, 10, 104, TEXT, "STATIC", "Location:" },
    { 52, 44, 132, 10, 105, TEXT, "STATIC", "" },
    { 8, 56, 40, 10, 106, TEXT, "STATIC", "Size:" },
    { 52, 56, 132, 10, 107, TEXT, "STATIC", "" },
    { 8, 68, 40, 10, 108, TEXT, "STATIC", "Modified:" },
    { 52, 68, 132, 10, 109, TEXT, "STATIC", "" },
    { 8, 90, 52, 10, IDC_READONLY, CHECK, "BUTTON", "&Read-only" },
    { 68, 90, 44, 10, IDC_HIDDEN, CHECK, "BUTTON", "Hi&dden" },
    { 120, 90, 44, 10, IDC_ARCHIVE, CHECK, "BUTTON", "Ar&chive" },
    { 84, 111, 48, 13, IDOK, BS_DEFPUSHBUTTON | WS_TABSTOP | WS_VISIBLE, "BUTTON", "OK" },
    { 136, 111, 48, 13, IDCANCEL, BS_PUSHBUTTON | WS_TABSTOP | WS_VISIBLE, "BUTTON", "Cancel" },
};

static fold_win  *props_f;
static fold_item *props_it;
static DWORD      disk_free, disk_all;

/* a drive's room as a cake: the used part blue, the free one magenta */
static void draw_cake(HWND dlg)
{
    PAINTSTRUCT ps;
    HDC dc = BeginPaint(dlg, &ps);
    if (props_it->type == T_DRIVE && disk_all) {
        RECT r = { 118, 82, 178, 104 };
        MapDialogRect(dlg, &r);
        int cx = (r.left + r.right) / 2, cy = (r.top + r.bottom) / 2, rx = (r.right - r.left) / 2;
        int ry = (r.bottom - r.top) / 2, depth = 6;
        DWORD used = disk_all - disk_free;
        /* the end of the used part, clockwise from the right, in steps of
         * 15 degrees */
        int part = (int)(used / (disk_all / 360 + 1));
        static const signed char cosv[] = { 100, 97, 87, 71, 50, 26, 0 };
        int q = part / 90, a = (part % 90) / 15, c = cosv[a], s = cosv[6 - a];
        int ux = q == 0 ? c : q == 1 ? -s : q == 2 ? -c : s, uy = q == 0 ? s : q == 1 ? c : q == 2 ? -s : -c;
        HBRUSH blue = CreateSolidBrush(RGB(0, 0, 255)), pink = CreateSolidBrush(RGB(255, 0, 255));
        HBRUSH side = CreateSolidBrush(part >= 90 ? RGB(0, 0, 128) : RGB(128, 0, 128));
        HGDIOBJ was = SelectObject(dc, side);
        Ellipse(dc, r.left, r.top + depth, r.right, r.bottom + depth);
        SelectObject(dc, pink);
        Ellipse(dc, r.left, r.top, r.right, r.bottom);
        SelectObject(dc, blue);
        if (part >= 345)
            Ellipse(dc, r.left, r.top, r.right, r.bottom);
        else if (part >= 15)            /* Pie goes anticlockwise */
            Pie(dc, r.left, r.top, r.right, r.bottom, cx + ux * rx / 100, cy + uy * ry / 100, cx + rx, cy);
        SelectObject(dc, was);
        DeleteObject(blue);
        DeleteObject(pink);
        DeleteObject(side);
    }
    EndPaint(dlg, &ps);
}

static BOOL CALLBACK PropsProc(HWND dlg, UINT msg, WPARAM wp, LPARAM lp)
{
    fold_win *f = props_f;
    fold_item *it = props_it;
    char t[MAXPATH + 16], k[24];
    (void)lp;
    switch (msg) {
    case WM_INITDIALOG:
        SendDlgItemMessage(dlg, 100, STM_SETICON, icon_of(f, it), 0);
        show_name(it, t, sizeof(t));
        SetDlgItemText(dlg, 101, t);
        lstrcat(t, " Properties");
        SetWindowText(dlg, t);
        type_name(it, t, sizeof(t));
        SetDlgItemText(dlg, 103, t);
        if (it->type == T_DRIVE) {
            SetDlgItemText(dlg, 104, "Used:");
            SetDlgItemText(dlg, 106, "Free:");
            SetDlgItemText(dlg, 108, "Capacity:");
            disk_free = disk_all = 0;
            GetDiskFreeSpaceN((int)it->size, &disk_free, &disk_all);
            megabytes(disk_all - disk_free, t);
            SetDlgItemText(dlg, 105, t);
            megabytes(disk_free, t);
            SetDlgItemText(dlg, 107, t);
            megabytes(disk_all, t);
            SetDlgItemText(dlg, 109, t);
        } else {
            SetDlgItemText(dlg, 105, f->path);
            if (it->type != T_DIR) {
                kilobytes(it->size, k);
                wsprintf(t, "%s (%lu bytes)", k, (unsigned long)it->size);
                SetDlgItemText(dlg, 107, t);
            } else {
                SetDlgItemText(dlg, 106, "");
            }
            when(it, t);
            SetDlgItemText(dlg, 109, t);
            CheckDlgButton(dlg, IDC_READONLY, (it->attr & 1) != 0);
            CheckDlgButton(dlg, IDC_HIDDEN, (it->attr & 2) != 0);
            CheckDlgButton(dlg, IDC_ARCHIVE, (it->attr & 0x20) != 0);
        }
        for (int id = IDC_READONLY; id <= IDC_ARCHIVE; id++)
            if (it->type == T_DRIVE)
                ShowWindow(GetDlgItem(dlg, id), SW_HIDE);
            else if (it->type == T_DIR)
                EnableWindow(GetDlgItem(dlg, id), FALSE);
        p98_center(dlg);
        return TRUE;
    case WM_PAINT:
        draw_cake(dlg);
        return TRUE;
    case WM_COMMAND:
        if (wp == IDOK && it->type >= T_PROGRAM) {
            BYTE a = (BYTE)((it->attr & ~0x23) | (IsDlgButtonChecked(dlg, IDC_READONLY) ? 1 : 0) |
                            (IsDlgButtonChecked(dlg, IDC_HIDDEN) ? 2 : 0) |
                            (IsDlgButtonChecked(dlg, IDC_ARCHIVE) ? 0x20 : 0));
            full_path(f, it, t);
            if (a != it->attr && !SetFileAttributes(t, a))
                MessageBox(dlg, "The attributes cannot be changed: access is denied.", P98_TITLE,
                           MB_OK | MB_ICONSTOP);
            else
                it->attr = a;
        }
        if (wp == IDOK || wp == IDCANCEL) {
            EndDialog(dlg, (int)wp);
            return TRUE;
        }
        break;
    }
    return FALSE;
}

static void properties(fold_win *f)
{
    int i = selected(f), g = group_of(f);
    if (i < 0)
        return;
    fold_item *it = &f->it[i];
    if (it->type == T_ITEM) {
        if (g >= 0 && pm_edit_item(f->h, &pm_groups[g].it[it->size]))
            pm_items_changed(&pm_groups[g]);
    } else if (it->type == T_GROUP) {
        rename_item(f);
    } else if (it->type == T_CONTROL || it->type == T_PRINTERS || it->type == T_PROGRAMS) {
        open_item(f, i);
    } else {
        props_f = f;
        props_it = it;
        DialogBoxIndirectN(p98.inst, &props_tpl, props_items, f->h, PropsProc);
    }
}

/* ---------------------------------------------------------------- a name asked for */

static const DLGTEMPLATE_N name_tpl = {
    WS_POPUP | WS_CAPTION | WS_SYSMENU | DS_MODALFRAME, 4, 40, 50, 180, 48, NULL, NULL, "", 8, "MS Sans Serif"
};
static const DLGITEM_N name_items[] = {
    { 8, 8, 160, 10, 101, SS_LEFT | WS_VISIBLE, "STATIC", "" },
    { 8, 20, 108, 12, 100, ES_LEFT | ES_AUTOHSCROLL | WS_BORDER | WS_TABSTOP | WS_VISIBLE, "EDIT", "" },
    { 126, 6, 48, 13, IDOK, BS_DEFPUSHBUTTON | WS_TABSTOP | WS_VISIBLE, "BUTTON", "OK" },
    { 126, 23, 48, 13, IDCANCEL, BS_PUSHBUTTON | WS_TABSTOP | WS_VISIBLE, "BUTTON", "Cancel" },
};
static struct { const char *title, *prompt; char *name; int size; } ask;

static BOOL CALLBACK NameProc(HWND dlg, UINT msg, WPARAM wp, LPARAM lp)
{
    (void)lp;
    if (msg == WM_INITDIALOG) {
        SetWindowText(dlg, ask.title);
        SetDlgItemText(dlg, 101, ask.prompt);
        SetDlgItemText(dlg, 100, ask.name);
        SendDlgItemMessage(dlg, 100, EM_LIMITTEXT, (WPARAM)(ask.size - 1), 0);
        p98_center(dlg);
        return TRUE;
    }
    if (msg == WM_COMMAND && (wp == IDOK || wp == IDCANCEL)) {
        if (wp == IDOK)
            GetDlgItemText(dlg, 100, ask.name, ask.size);
        EndDialog(dlg, (int)wp);
        return TRUE;
    }
    return FALSE;
}

BOOL p98_ask_name(HWND owner, const char *title, const char *prompt, char *name, int size)
{
    ask.title = title;
    ask.prompt = prompt;
    ask.name = name;
    ask.size = size;
    return DialogBoxIndirectN(p98.inst, &name_tpl, name_items, owner, NameProc) == IDOK;
}

/* ---------------------------------------------------------------- drawing */

static void cell_text(HDC dc, const char *s, int x, int y, int w, int right)
{
    RECT r = { x + 2, y, x + w - 4, y + max(p98.line_h + 3, 18) };
    DrawText(dc, s, -1, &r, DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX | DT_END_ELLIPSIS | (right ? DT_RIGHT : 0));
}

static void draw_item(fold_win *f, HDC dc, int i, int focus)
{
    RECT r;
    char t[40];
    fold_item *it = &f->it[i];
    item_rect(f, i, &r);
    show_name(it, t, sizeof(t));
    COLORREF ink = GetSysColor(COLOR_WINDOWTEXT);
    if (f->view == 0) {
        p98_draw_cell(dc, &r, icon_of(f, it), t, it->sel, focus, ink, (COLORREF)-1);
        return;
    }
    DrawIconEx(dc, r.left + 1, (r.top + r.bottom - 16) / 2, icon_of(f, it), 16, 16, 0, 0, DI_NORMAL);
    int room = (f->view == 2 ? columns[0] : f->cw - 4) - 20;
    int w = min(LOWORD(GetTextExtent(dc, t, lstrlen(t))) + 6, room);
    if (it->sel) {
        RECT s = { r.left + 19, r.top + 1, r.left + 19 + w, r.bottom - 1 };
        FillRect(dc, &s, (HBRUSH)((focus ? COLOR_HIGHLIGHT : COLOR_BTNFACE) + 1));
        SetTextColor(dc, GetSysColor(focus ? COLOR_HIGHLIGHTTEXT : COLOR_BTNTEXT));
    } else {
        SetTextColor(dc, ink);
    }
    cell_text(dc, t, r.left + 20, r.top, room, 0);
    if (f->view != 2)
        return;
    SetTextColor(dc, ink);
    int x = r.left + columns[0];
    t[0] = 0;
    if (it->type >= T_PROGRAM)
        kilobytes(it->size, t);
    cell_text(dc, t, x, r.top, columns[1], 1);
    type_name(it, t, sizeof(t));
    cell_text(dc, t, x += columns[1], r.top, columns[2], 0);
    t[0] = 0;
    if (it->type >= T_DIR)
        when(it, t);
    cell_text(dc, t, x + columns[2], r.top, columns[3], 0);
}

static void draw_tools(fold_win *f, HDC dc, const RECT *rc)
{
    RECT r = { 0, 0, rc->right, TOOL_H }, u = { 2, 2, 2 + BOX_UP_W, TOOL_H - 2 };
    char t[MAXPATH];
    int off = f->kind == FOLD_COMPUTER;
    FillRect(dc, &r, (HBRUSH)(COLOR_BTNFACE + 1));
    DrawEdge(dc, &u, f->up_down ? EDGE_SUNKEN : EDGE_RAISED, BF_RECT | BF_SOFT);
    /* the folder's arrow */
    HBRUSH ink = GetSysColorBrush(off ? COLOR_BTNSHADOW : COLOR_BTNTEXT);
    int cx = (u.left + u.right) / 2 + f->up_down, cy = (u.top + u.bottom) / 2 + f->up_down;
    for (int i = 0; i < 5; i++) {
        RECT a = { cx - i, cy - 6 + i, cx + i + 1, cy - 5 + i };
        FillRect(dc, &a, ink);
    }
    RECT a = { cx - 1, cy - 1, cx + 2, cy + 6 };
    FillRect(dc, &a, ink);
    SetRect(&a, cx - 1, cy + 4, cx + 7, cy + 6);
    FillRect(dc, &a, ink);
    SetRect(&r, 34, 3, max(rc->right - 3, 40), TOOL_H - 3);
    DrawEdge(dc, &r, EDGE_SUNKEN, BF_RECT | BF_ADJUST);
    FillRect(dc, &r, (HBRUSH)(COLOR_WINDOW + 1));
    DrawIconEx(dc, r.left + 2, (r.top + r.bottom - 16) / 2, GetWindowIconN(f->h, FALSE), 16, 16, 0, 0, DI_NORMAL);
    r.left += 22;
    GetWindowText(f->h, t, sizeof(t));
    SetTextColor(dc, GetSysColor(COLOR_WINDOWTEXT));
    DrawText(dc, t, -1, &r, DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX | DT_END_ELLIPSIS);
}

static void draw_status(fold_win *f, HDC dc, const RECT *rc)
{
    RECT r = { 0, rc->bottom - status_h(), rc->right, rc->bottom };
    char t[96], k[24];
    DWORD bytes = 0, free_b, total;
    int n = count_sel(f), i = selected(f);
    FillRect(dc, &r, (HBRUSH)(COLOR_BTNFACE + 1));
    r.top += 1;
    DrawEdge(dc, &r, BDR_SUNKENOUTER, BF_RECT | BF_ADJUST);
    if (n)
        wsprintf(t, "%d object(s) selected", n);
    else
        wsprintf(t, "%d object(s)", f->n);
    if (f->kind == FOLD_DIR) {
        for (int k2 = 0; k2 < f->n; k2++)
            if (f->it[k2].type >= T_PROGRAM && (!n || f->it[k2].sel))
                bytes += f->it[k2].size;
        megabytes(bytes, k);
        wsprintf(t + lstrlen(t), "    %s", k);
    } else if (n == 1 && f->it[i].type == T_DRIVE && GetDriveType((int)f->it[i].size) != DRIVE_REMOVABLE &&
               GetDiskFreeSpaceN((int)f->it[i].size, &free_b, &total)) {
        megabytes(free_b, k);
        wsprintf(t, "Free Space: %s, ", k);
        megabytes(total, k);
        wsprintf(t + lstrlen(t), "Capacity: %s", k);
    }
    r.left += 4;
    SetTextColor(dc, GetSysColor(COLOR_BTNTEXT));
    DrawText(dc, t, -1, &r, DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX | DT_END_ELLIPSIS);
}

static void draw_header(fold_win *f, HDC dc, const RECT *rc)
{
    static const char *const names[] = { "Name", "Size", "Type", "Modified" };
    int x = 0, h = p98.line_h + 6;
    for (int i = 0; i < 5; i++) {
        RECT r = { x, TOOL_H, i < 4 ? x + columns[i] + (i ? 0 : 2) : max(rc->right, x), TOOL_H + h };
        x = r.right;
        if (r.left >= r.right)
            break;
        DrawEdge(dc, &r, EDGE_RAISED, BF_RECT | BF_SOFT | BF_ADJUST | BF_MIDDLE);
        r.left += 4;
        SetTextColor(dc, GetSysColor(COLOR_BTNTEXT));
        if (i < 4)
            DrawText(dc, names[i], -1, &r, DT_SINGLELINE | DT_VCENTER | (i == 1 ? DT_RIGHT : 0));
    }
    (void)f;
}

static void paint(fold_win *f)
{
    PAINTSTRUCT ps;
    RECT rc, b, r, x;
    HDC dc = BeginPaint(f->h, &ps);
    if (!IsIconic(f->h)) {
        int focus = GetFocus() == f->h;
        HGDIOBJ font = SelectObject(dc, GetStockObject(ANSI_VAR_FONT));
        GetClientRect(f->h, &rc);
        body(f, &b);
        SetBkMode(dc, TRANSPARENT);
        if (ps.rcPaint.top < TOOL_H)
            draw_tools(f, dc, &rc);
        if (f->view == 2 && ps.rcPaint.top < b.top && ps.rcPaint.bottom > TOOL_H)
            draw_header(f, dc, &rc);
        if (ps.rcPaint.bottom > b.bottom)
            draw_status(f, dc, &rc);
        if (IntersectRect(&x, &b, &ps.rcPaint)) {
            SaveDC(dc);
            IntersectClipRect(dc, b.left, b.top, b.right, b.bottom);
            FillRect(dc, &x, (HBRUSH)(COLOR_WINDOW + 1));
            for (int i = 0; i < f->n; i++) {
                RECT c;
                item_rect(f, i, &r);
                if (IntersectRect(&c, &r, &x))
                    draw_item(f, dc, i, focus);
            }
            RestoreDC(dc, -1);
        }
        SelectObject(dc, font);
    }
    EndPaint(f->h, &ps);
}

/* one more of the programs seen has its own icon */
static void read_icon(fold_win *f)
{
    RECT b, r, x;
    char path[MAXPATH + 16];
    if (f->kind != FOLD_DIR || f->icons >= MAXICONS || IsIconic(f->h))
        return;
    body(f, &b);
    for (int i = 0; i < f->n; i++) {
        fold_item *it = &f->it[i];
        item_rect(f, i, &r);
        if (it->type != T_PROGRAM || it->icon_read || !IntersectRect(&x, &r, &b))
            continue;
        full_path(f, it, path);
        it->icon_read = 1;
        it->icon = ExtractIconN(path);
        if (it->icon) {
            f->icons++;
            redraw(f, i);
        }
        return;
    }
}

/* ---------------------------------------------------------------- the window */

static void set_view(fold_win *f, int view)
{
    f->view = last_view = view;
    char t[8];
    wsprintf(t, "%d", view);
    WritePrivateProfileString("Settings", "View", t, P98_INI);
    f->scroll = 0;
    layout(f);
    InvalidateRect(f->h, NULL, FALSE);
}

static void set_sort(fold_win *f, int how)
{
    f->sort = how;
    sort_items(f);
    InvalidateRect(f->h, NULL, FALSE);
}

static void command(fold_win *f, int id)
{
    int i = selected(f), g = group_of(f);
    char t[MAXPATH + 20];
    switch (id) {
    case IDM_OPEN:     open_item(f, i); break;
    case IDM_EXPLORE:
        lstrcpy(t, "WINFILE.EXE");
        if (f->kind == FOLD_DIR)
            wsprintf(t, "WINFILE.EXE %s", f->path);
        pm_run(f->h, t, 0);
        break;
    case IDM_NEWDIR:   new_folder(f); break;
    case IDM_NEWITEM: {
        pm_item it = { "", "", 0, 0 };
        if (g < 0 || pm_groups[g].n >= MAXITEMS || !pm_edit_item(f->h, &it))
            break;
        pm_groups[g].it[pm_groups[g].n++] = it;
        pm_items_changed(&pm_groups[g]);
        break;
    }
    case IDM_NEWGROUP: {
        char name[32] = "";
        HWND h = f->h;
        if (pm_edit_group(h, name, sizeof(name)) && pm_add_group(name) < 0 && IsWindow(h))
            message(f, "There are too many groups.", MB_OK | MB_ICONEXCLAMATION);
        break;
    }
    case IDM_SHORTCUT: make_shortcut(f); break;
    case IDM_DELETE:   delete_items(f); break;
    case IDM_RENAME:   rename_item(f); break;
    case IDM_PROPS:    properties(f); break;
    case IDM_CLOSE:    SendMessage(f->h, WM_CLOSE, 0, 0); break;
    case IDM_LARGE:
    case IDM_SMALL:
    case IDM_DETAILS:  set_view(f, id - IDM_LARGE); break;
    case IDM_BYNAME:
    case IDM_BYSIZE:
    case IDM_BYTYPE:
    case IDM_BYDATE:   set_sort(f, id); break;
    case IDM_REFRESH:  refresh(f); break;
    case IDM_UP:       go_up(f); break;
    case IDM_SELALL:   select_range(f, 0, f->n - 1, max(f->caret, 0)); break;
    case IDM_ABOUT:
        message(f, "PROG98\n\nA shell for WINN in the style of Windows 95 and 98.", MB_OK | MB_ICONINFORMATION);
        break;
    }
}

/* File: what can be done here; also the context menu's items */
static void fill_file(fold_win *f, HMENU m, int context)
{
    int one = selected(f) >= 0, disk = f->kind == FOLD_COMPUTER;
    UINT some = one ? MF_STRING : MF_STRING | MF_GRAYED, own = one && !disk ? MF_STRING : MF_STRING | MF_GRAYED;
    if (one || !context) {
        AppendMenu(m, some, IDM_OPEN, "&Open");
        SetMenuDefaultItem(m, IDM_OPEN, FALSE);
    }
    if (f->kind == FOLD_DIR || disk)
        AppendMenu(m, MF_STRING, IDM_EXPLORE, "&Explore");
    if (!one || !context) {
        if (f->kind == FOLD_DIR)
            AppendMenu(m, MF_STRING, IDM_NEWDIR, "&New Folder...");
        if (f->kind == FOLD_GROUP)
            AppendMenu(m, MF_STRING, IDM_NEWITEM, "&New Item...");
        if (f->kind == FOLD_PROGRAMS)
            AppendMenu(m, MF_STRING, IDM_NEWGROUP, "&New Group...");
    }
    if (one || !context) {
        AppendMenu(m, MF_SEPARATOR, 0, NULL);
        AppendMenu(m, some, IDM_SHORTCUT, "Create &Shortcut on Desktop");
        AppendMenu(m, own, IDM_DELETE, "&Delete");
        AppendMenu(m, own, IDM_RENAME, "Rena&me...");
        AppendMenu(m, some, IDM_PROPS, "P&roperties");
    }
}

static void fill_view(fold_win *f, HMENU m)
{
    AppendMenu(m, MF_STRING, IDM_LARGE, "Lar&ge Icons");
    AppendMenu(m, MF_STRING, IDM_SMALL, "S&mall Icons");
    AppendMenu(m, MF_STRING, IDM_DETAILS, "&Details");
    CheckMenuRadioItem(m, IDM_LARGE, IDM_DETAILS, (UINT)(IDM_LARGE + f->view), MF_BYCOMMAND);
    AppendMenu(m, MF_SEPARATOR, 0, NULL);
    HMENU by = CreatePopupMenu();
    AppendMenu(by, MF_STRING, IDM_BYNAME, "by &Name");
    AppendMenu(by, MF_STRING, IDM_BYTYPE, "by &Type");
    AppendMenu(by, MF_STRING, IDM_BYSIZE, "by &Size");
    AppendMenu(by, MF_STRING, IDM_BYDATE, "by &Date");
    CheckMenuItem(by, (UINT)f->sort, MF_CHECKED);
    AppendMenu(m, f->kind == FOLD_DIR ? MF_POPUP : MF_POPUP | MF_GRAYED, (UINT)by, "Arrange &Icons");
    AppendMenu(m, MF_SEPARATOR, 0, NULL);
    AppendMenu(m, f->kind == FOLD_COMPUTER ? MF_STRING | MF_GRAYED : MF_STRING, IDM_UP, "&Up One Level\tBackspace");
    AppendMenu(m, MF_STRING, IDM_REFRESH, "&Refresh\tF5");
}

static void init_popup(fold_win *f, HMENU menu)
{
    HMENU bar = GetMenu(f->h);
    int which = GetSubMenu(bar, 0) == menu ? 0 : GetSubMenu(bar, 1) == menu ? 1 : -1;
    if (which < 0)
        return;
    while (GetMenuItemCount(menu) > 0)
        DeleteMenu(menu, 0, MF_BYPOSITION);
    if (which) {
        fill_view(f, menu);
        return;
    }
    fill_file(f, menu, 0);
    AppendMenu(menu, MF_SEPARATOR, 0, NULL);
    AppendMenu(menu, MF_STRING, IDM_SELALL, "Select &All\tCtrl+A");
    AppendMenu(menu, MF_SEPARATOR, 0, NULL);
    AppendMenu(menu, MF_STRING, IDM_CLOSE, "&Close");
}

static void context_menu(fold_win *f, int x, int y)
{
    HMENU m = CreatePopupMenu();
    HWND h = f->h;
    POINT p = { x, y };
    if (selected(f) < 0) {
        fill_view(f, m);
        AppendMenu(m, MF_SEPARATOR, 0, NULL);
    }
    fill_file(f, m, 1);
    ClientToScreen(h, &p);
    int id = TrackPopupMenu(m, TPM_RIGHTBUTTON | TPM_RETURNCMD, p.x, p.y, 0, h, NULL);
    DestroyMenu(m);
    if (id && IsWindow(h))
        command(f, id);
}

static void key(fold_win *f, int vk)
{
    RECT b;
    int i = f->caret, page;
    body(f, &b);
    page = max(1, (b.bottom - b.top) / f->ch) * f->cols;
    switch (vk) {
    case VK_RETURN: command(f, IDM_OPEN); return;
    case VK_DELETE: command(f, IDM_DELETE); return;
    case VK_BACK:   go_up(f); return;
    case VK_F2:     command(f, IDM_RENAME); return;
    case VK_F5:     command(f, IDM_REFRESH); return;
    case 'A':
        if (GetKeyState(VK_CONTROL) < 0)
            command(f, IDM_SELALL);
        return;
    case VK_APPS: {
        RECT r = b;
        if (selected(f) >= 0)
            item_rect(f, selected(f), &r);
        context_menu(f, r.left + 20, r.top + 20);
        return;
    }
    case VK_LEFT:  i = max(i - 1, 0); break;
    case VK_RIGHT: i = i + 1; break;
    case VK_UP:    i = i >= f->cols ? i - f->cols : max(i, 0); break;
    case VK_DOWN:  i = i < 0 ? 0 : i + f->cols < f->n ? i + f->cols : i; break;
    case VK_PRIOR: i = max(i - page, 0); break;
    case VK_NEXT:  i = i + page; break;
    case VK_HOME:  i = 0; break;
    case VK_END:   i = f->n - 1; break;
    default: return;
    }
    i = min(i, f->n - 1);
    if (i < 0)
        return;
    if (GetKeyState(VK_SHIFT) < 0)
        select_range(f, max(f->caret, 0), i, i);
    else
        select_range(f, i, i, i);
    see(f, i);
}

/* a letter: the next item that begins with it */
static void letter(fold_win *f, int c)
{
    char a[2] = { (char)c, 0 }, b[2] = { 0, 0 };
    AnsiUpper(a);
    for (int k = 1; c > ' ' && k <= f->n; k++) {
        int i = (max(f->caret, -1) + k) % f->n;
        b[0] = f->it[i].name[0];
        AnsiUpper(b);
        if (b[0] == a[0]) {
            select_range(f, i, i, i);
            see(f, i);
            return;
        }
    }
}

static void button_down(fold_win *f, int x, int y, WPARAM keys)
{
    if (y < TOOL_H) {
        if (x < BOX_UP_W + 2 && f->kind != FOLD_COMPUTER) {
            f->up_down = 1;
            RECT r = { 0, 0, BOX_UP_W + 4, TOOL_H };
            InvalidateRect(f->h, &r, FALSE);
            SetCapture(f->h);
        }
        return;
    }
    if (f->view == 2 && y < TOOL_H + p98.line_h + 6) {
        int c = 0, at = columns[0] + 2;
        while (c < 4 && x >= at)
            at += ++c < 4 ? columns[c] : 0;
        if (c < 4)
            command(f, IDM_BYNAME + c);
        return;
    }
    int i = hit(f, x, y);
    if (i >= 0 && (keys & MK_CONTROL)) {
        f->it[i].sel = !f->it[i].sel;
        f->caret = i;
        redraw(f, i);
        redraw_status(f);
    } else if (i >= 0 && (keys & MK_SHIFT)) {
        select_range(f, max(f->caret, 0), i, f->caret);
    } else {
        select_range(f, i, i, i);
    }
}

static LRESULT CALLBACK FoldProc(HWND h, UINT msg, WPARAM wp, LPARAM lp)
{
    fold_win *f = (fold_win *)(intptr_t)GetWindowLong(h, 0);
    int x = (short)LOWORD(lp), y = (short)HIWORD(lp);
    if (msg == WM_CREATE) {
        f = (fold_win *)galloc(sizeof(*f));
        if (!f)
            return -1;
        f->h = h;
        f->caret = -1;
        f->kind = FOLD_COMPUTER;
        f->sort = IDM_BYNAME;
        f->view = last_view;
        f->next = windows_;
        windows_ = f;
        SetWindowLong(h, 0, (LONG)(intptr_t)f);
        SetTimer(h, 1, 100, NULL);
        return 0;
    }
    if (!f)
        return DefWindowProc(h, msg, wp, lp);
    switch (msg) {
    case WM_ERASEBKGND:
        return 1;
    case WM_PAINT:
        paint(f);
        return 0;
    case WM_SIZE:
        if (wp != SIZE_MINIMIZED) {
            layout(f);
            InvalidateRect(h, NULL, FALSE);
        }
        return 0;
    case WM_SETFOCUS:
    case WM_KILLFOCUS:
        for (int i = 0; i < f->n; i++)
            if (f->it[i].sel)
                redraw(f, i);
        return 0;
    case WM_TIMER:
        read_icon(f);
        return 0;
    case WM_VSCROLL: {
        RECT b;
        body(f, &b);
        int line = f->view ? f->ch : f->ch / 2, page = max(b.bottom - b.top - f->ch, f->ch);
        switch (wp) {
        case SB_LINEUP:   scroll_to(f, f->scroll - line); break;
        case SB_LINEDOWN: scroll_to(f, f->scroll + line); break;
        case SB_PAGEUP:   scroll_to(f, f->scroll - page); break;
        case SB_PAGEDOWN: scroll_to(f, f->scroll + page); break;
        case SB_THUMBTRACK:
        case SB_THUMBPOSITION: scroll_to(f, x); break;
        }
        return 0;
    }
    case WM_LBUTTONDOWN:
        button_down(f, x, y, wp);
        return 0;
    case WM_LBUTTONUP:
        if (f->up_down) {
            RECT r = { 0, 0, BOX_UP_W + 4, TOOL_H };
            f->up_down = 0;
            ReleaseCapture();
            InvalidateRect(h, &r, FALSE);
            if (y >= 0 && y < TOOL_H && x >= 0 && x < BOX_UP_W + 2)
                go_up(f);
        }
        return 0;
    case WM_LBUTTONDBLCLK: {
        int i = hit(f, x, y);
        if (y < TOOL_H)
            button_down(f, x, y, wp);
        else if (i >= 0)
            open_item(f, i);
        return 0;
    }
    case WM_RBUTTONDOWN: {
        int i = hit(f, x, y);
        if (i < 0 || !f->it[i].sel)
            select_range(f, i, i, i);
        return 0;
    }
    case WM_RBUTTONUP: {
        RECT b;
        POINT p = { x, y };
        body(f, &b);
        if (PtInRect(&b, p))
            context_menu(f, x, y);
        return 0;
    }
    case WM_KEYDOWN:
        key(f, (int)wp);
        return 0;
    case WM_SYSKEYDOWN:
        if (wp == VK_F10 && GetKeyState(VK_SHIFT) < 0) {
            key(f, VK_APPS);
            return 0;
        }
        break;
    case WM_CHAR:
        if (GetKeyState(VK_CONTROL) >= 0)
            letter(f, (int)wp);
        return 0;
    case WM_INITMENUPOPUP:
        if (!HIWORD(lp))
            init_popup(f, (HMENU)wp);
        return 0;
    case WM_COMMAND:
        command(f, (int)wp);
        return 0;
    case WM_DESTROY:
        for (fold_win **at = &windows_; *at; at = &(*at)->next)
            if (*at == f) {
                *at = f->next;
                break;
            }
        SetWindowLong(h, 0, 0);
        drop_items(f);
        gfree(f);
        return 0;
    }
    return DefWindowProc(h, msg, wp, lp);
}

BOOL p98_folder_init(void)
{
    WNDCLASS wc;
    memset(&wc, 0, sizeof(wc));
    wc.style = CS_DBLCLKS;
    wc.lpfnWndProc = FoldProc;
    wc.cbWndExtra = sizeof(LONG);
    wc.hInstance = p98.inst;
    wc.hIcon = p98_own_icon(ICO_FOLDER);
    wc.hCursor = LoadCursor(0, IDC_ARROW);
    wc.hbrBackground = (HBRUSH)(COLOR_WINDOW + 1);
    wc.lpszClassName = "CabinetWClass";
    last_view = (int)GetPrivateProfileInt("Settings", "View", 0, P98_INI) % 3;
    return RegisterClass(&wc);
}

/* its window comes forward, if it has one */
void p98_open_folder(int kind, const char *path)
{
    static int places;
    char p[MAXPATH];
    if (!folder_path(p98.desk ? p98.desk : p98.bar, kind, path, p))
        return;
    for (fold_win *f = windows_; f; f = f->next)
        if (f->kind == kind && !lstrcmpi(f->path, p)) {
            if (IsIconic(f->h))
                ShowWindow(f->h, SW_RESTORE);
            BringWindowToTop(f->h);
            return;
        }
    RECT w;
    SystemParametersInfo(SPI_GETWORKAREA, 0, &w, 0);
    int cx = min(w.right - w.left - 80, 460), cy = min(w.bottom - w.top - 60, 300);
    int d = (places++ % 5) * 22;
    HMENU bar = CreateMenu(), help = CreatePopupMenu();
    AppendMenu(help, MF_STRING, IDM_ABOUT, "&About PROG98");
    AppendMenu(bar, MF_POPUP, (UINT)CreatePopupMenu(), "&File");
    AppendMenu(bar, MF_POPUP, (UINT)CreatePopupMenu(), "&View");
    AppendMenu(bar, MF_POPUP, (UINT)help, "&Help");
    HWND h = CreateWindow("CabinetWClass", "", WS_OVERLAPPEDWINDOW | WS_VSCROLL, w.left + 90 + d, w.top + 14 + d,
                          cx, cy, 0, bar, p98.inst, NULL);
    if (!h) {
        DestroyMenu(bar);
        return;
    }
    go((fold_win *)(intptr_t)GetWindowLong(h, 0), kind, p);
    ShowWindow(h, SW_SHOWNORMAL);
}

/* the groups changed: the windows that show them */
void p98_groups_changed(void)
{
    for (fold_win *f = windows_; f; f = f->next) {
        if (f->kind == FOLD_GROUP && group_of(f) < 0) {     /* it is no more */
            f->kind = FOLD_PROGRAMS;
            f->path[0] = 0;
            set_title(f);
        }
        if (f->kind == FOLD_GROUP || f->kind == FOLD_PROGRAMS)
            refresh(f);
    }
}
