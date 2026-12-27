/*
 * p98file.c - PROG98's work with files: copying, moving and deleting them
 * with all they have, the Recycle Bin, Cut, Copy and Paste, and dragging
 * them to a folder, the desktop, a program's icon or another program's
 * window (WM_DROPFILES).
 *
 * A list of files is their full paths, each with its NUL, one more NUL at
 * the end. While an operation runs the other windows live on: it takes the
 * messages there are between two pieces of a file.
 *
 * The Recycle Bin is Windows 98's: a hidden directory RECYCLED on every
 * hard disk, the files in it as DC1.TXT (the drive, a number, the file's
 * extension), where they were in its file INFO2.
 *
 * Copyright (c) 2026 murm386 contributors. MIT License.
 */
#include <string.h>
#include "windows.h"
#include "prog98.h"

#define COPY_BUF    16384

/* ---------------------------------------------------------------- memory, names, lists */

/* zeroed memory; the handle is kept in front of the block */
void *p98_alloc(DWORD n)
{
    HGLOBAL g = GlobalAlloc(GMEM_FIXED | GMEM_ZEROINIT, n + 8);
    BYTE *p = g ? (BYTE *)GlobalLock(g) : NULL;
    if (!p)
        return NULL;
    *(HGLOBAL *)p = g;
    return p + 8;
}

void p98_free(void *p)
{
    if (p) {
        HGLOBAL g = *(HGLOBAL *)((BYTE *)p - 8);
        GlobalUnlock(g);
        GlobalFree(g);
    }
}

const char *p98_next(const char *file) { return file + lstrlen(file) + 1; }

static int count(const char *files)
{
    int n = 0;
    for (; *files; files = p98_next(files))
        n++;
    return n;
}

static int entry(const char *path, WINFIND_N *e) { return WinFindFilesN(path, 0x37, e, 1) > 0; }

BOOL p98_is_directory(const char *name)
{
    char path[P98_PATH];
    lstrcpyn(path, name, sizeof(path));
    AnsiUpper(path);
    int n = lstrlen(path);
    if (n == 3 && path[1] == ':' && path[2] == '\\')
        return TRUE;
    if (n && path[n - 1] == '\\')
        path[n - 1] = 0;
    DWORD a = path[0] ? GetFileAttributes(path) : 0xFFFFFFFFUL;
    return a != 0xFFFFFFFFUL && (a & 0x10);
}

/* the directory a file is in, with its '\' */
static void parent_of(const char *path, char *out)
{
    int n = (int)(p98_name_of(path) - path);
    lstrcpyn(out, path, min(n + 1, P98_PATH));
}

static int is_in(const char *path, const char *dir)
{
    char p[P98_PATH];
    parent_of(path, p);
    return !lstrcmpi(p, dir);
}

/* dir is the directory path itself, or one within it */
static int is_within(const char *dir, const char *path)
{
    char head[P98_PATH];
    int n = lstrlen(path);
    lstrcpyn(head, dir, min(n + 1, (int)sizeof(head)));
    return !lstrcmpi(head, path) && (dir[n] == '\\' || !dir[n]);
}

static int same_drive(const char *a, const char *b) { return (a[0] | 0x20) == (b[0] | 0x20); }

/* a name that is not there yet: NOTES.TXT, NOTES-2.TXT... */
void p98_free_name(const char *dir, const char *name, char *out)
{
    WINFIND_N e;
    char base[10];
    int n = 0;
    wsprintf(out, "%s%s", dir, name);
    while (name[n] && name[n] != '.' && n < 8) {
        base[n] = name[n];
        n++;
    }
    base[n] = 0;
    for (int i = 2; i < 1000 && entry(out, &e); i++) {
        char tail[8];
        wsprintf(tail, "-%d", i);
        int room = min(n, 8 - lstrlen(tail));
        wsprintf(out, "%s", dir);
        lstrcpyn(out + lstrlen(out), base, room + 1);
        lstrcat(out, tail);
        lstrcat(out, name + n);
    }
}

/* ---------------------------------------------------------------- an operation: its window, its questions */

static struct {
    int   busy;
    const char *what;               /* "Copying" */
    HWND  owner, dlg, focus;
    DWORD since, looked;
    int   stop;                     /* Cancel, or an error that was told */
    int   all;                      /* Yes to All */
    BYTE *buf;
    DWORD done, size;               /* of the file */
    int   files;
    int   shown;                    /* the dialog has this name */
    char  from[P98_PATH + 16], to[P98_PATH + 16];
} op;

#define IDC_NAME    100
#define IDC_FROM    101
#define IDC_COUNT   102
#define IDC_INTO    103

static const DLGTEMPLATE_N work_tpl = {
    WS_POPUP | WS_CAPTION | DS_MODALFRAME, 5, 40, 40, 200, 76, NULL, NULL, "", 8, "MS Sans Serif"
};
#define TEXT (SS_LEFT | SS_NOPREFIX | WS_VISIBLE)
#define PUSH (BS_PUSHBUTTON | WS_TABSTOP | WS_VISIBLE)
static const DLGITEM_N work_items[] = {
    { 8, 8, 184, 10, IDC_NAME, TEXT, "STATIC", "" },
    { 8, 19, 184, 10, IDC_FROM, TEXT, "STATIC", "" },
    { 8, 30, 184, 10, IDC_INTO, TEXT, "STATIC", "" },
    { 8, 60, 100, 10, IDC_COUNT, TEXT, "STATIC", "" },
    { 144, 58, 48, 13, IDCANCEL, PUSH, "BUTTON", "Cancel" },
};

static void gauge_rect(HWND dlg, RECT *r)
{
    SetRect(r, 8, 43, 192, 53);
    MapDialogRect(dlg, r);
}

static BOOL CALLBACK WorkProc(HWND dlg, UINT msg, WPARAM wp, LPARAM lp)
{
    (void)lp;
    if (msg == WM_INITDIALOG) {
        p98_center(dlg);
        return TRUE;
    }
    if (msg == WM_PAINT) {
        PAINTSTRUCT ps;
        RECT r;
        HDC dc = BeginPaint(dlg, &ps);
        gauge_rect(dlg, &r);
        DrawEdge(dc, &r, BDR_SUNKENOUTER, BF_RECT | BF_ADJUST);
        InflateRect(&r, -1, -1);
        const int w = r.right - r.left;
        RECT b = r;
        b.right = r.left + (op.size ? (int)((op.done >> 10) * (DWORD)w / ((op.size >> 10) + 1)) : 0);
        FillRect(dc, &b, (HBRUSH)(COLOR_HIGHLIGHT + 1));
        b.left = b.right;
        b.right = r.right;
        FillRect(dc, &b, (HBRUSH)(COLOR_BTNFACE + 1));
        EndPaint(dlg, &ps);
        return TRUE;
    }
    if (msg == WM_COMMAND && wp == IDCANCEL) {
        op.stop = 1;
        return TRUE;
    }
    return FALSE;
}

static void show_name(void)
{
    char t[P98_PATH + 10], dir[P98_PATH];
    op.shown = 1;
    SetDlgItemText(op.dlg, IDC_NAME, p98_name_of(op.from));
    parent_of(op.from, dir);
    wsprintf(t, "From: %s", dir);
    SetDlgItemText(op.dlg, IDC_FROM, t);
    parent_of(op.to, dir);
    wsprintf(t, op.to[0] ? "To: %s" : "", dir);
    SetDlgItemText(op.dlg, IDC_INTO, t);
    wsprintf(t, op.files == 1 ? "%d file" : "%d files", op.files);
    SetDlgItemText(op.dlg, IDC_COUNT, t);
}

/* the others' turn, now and then; the window once it takes longer */
static void breathe(void)
{
    MSG m;
    RECT r;
    DWORD now = GetTickCount();
    if (now - op.looked < 60)
        return;
    op.looked = now;
    if (!op.dlg && now - op.since > 600 && IsWindow(op.owner)) {
        op.dlg = CreateDialogIndirectN(p98.inst, &work_tpl, work_items, op.owner, WorkProc);
        if (op.dlg) {
            char t[20];
            wsprintf(t, "%s...", op.what);
            SetWindowText(op.dlg, t);
            ShowWindow(op.dlg, SW_SHOW);
        }
        op.shown = 0;
    }
    if (op.dlg) {
        if (!op.shown)
            show_name();
        gauge_rect(op.dlg, &r);
        InvalidateRect(op.dlg, &r, FALSE);
    }
    while (!op.stop && PeekMessage(&m, 0, 0, 0, PM_REMOVE)) {
        if (m.message == WM_QUIT) {
            PostQuitMessage((int)m.wParam);
            op.stop = 1;
        } else if (!op.dlg || !IsDialogMessage(op.dlg, &m)) {
            TranslateMessage(&m);
            DispatchMessage(&m);
        }
    }
}

BOOL p98_busy(void) { return op.busy; }

static int begin(HWND owner, const char *what)
{
    if (op.busy) {
        MessageBox(owner, "Files are being copied, moved or deleted. Wait until that is done.", P98_TITLE,
                   MB_OK | MB_ICONINFORMATION);
        return 0;
    }
    memset(&op, 0, sizeof(op));
    op.buf = (BYTE *)p98_alloc(COPY_BUF);
    if (!op.buf) {
        MessageBox(owner, "There is not enough memory.", P98_TITLE, MB_OK | MB_ICONSTOP);
        return 0;
    }
    op.busy = 1;
    op.what = what;
    op.owner = owner;
    op.focus = GetFocus();
    op.since = op.looked = GetTickCount();
    EnableWindow(owner, FALSE);
    SetCursor(LoadCursor(0, IDC_WAIT));
    return 1;
}

static void end(void)
{
    HWND dlg = op.dlg, owner = op.owner, focus = op.focus;
    p98_free(op.buf);
    op.buf = NULL;
    op.dlg = 0;
    op.busy = 0;
    if (IsWindow(owner))
        EnableWindow(owner, TRUE);
    if (dlg) {
        HWND a = GetActiveWindow();
        DestroyWindow(dlg);
        if (a == dlg && IsWindow(owner))
            SetActiveWindow(owner);
    }
    if (GetActiveWindow() == owner && IsWindow(focus))
        SetFocus(focus);                /* it had none while it was disabled */
    SetCursor(LoadCursor(0, IDC_ARROW));
}

static int question(const char *text, UINT how)
{
    HWND owner = op.dlg ? op.dlg : op.owner;
    SetCursor(LoadCursor(0, IDC_ARROW));
    int id = MessageBox(owner, text, P98_TITLE, how);
    if (IsWindow(op.owner))
        EnableWindow(op.owner, FALSE);
    op.looked = GetTickCount();
    SetCursor(LoadCursor(0, IDC_WAIT));
    return id;
}

/* it cannot be done: told, the operation ends */
static int failed(const char *path, const char *why)
{
    char t[260];
    if (op.stop)
        return 0;
    op.stop = 1;
    wsprintf(t, "%s '%s': %s.", op.what, p98_name_of(path), why);
    question(t, MB_OK | MB_ICONSTOP);
    return 0;
}

#define IDC_OLD     110
#define IDC_NEW     111
#define IDC_ALL     112
static const DLGTEMPLATE_N there_tpl = {
    WS_POPUP | WS_CAPTION | WS_SYSMENU | DS_MODALFRAME, 9, 30, 40, 220, 104, NULL, NULL, "Confirm File Replace", 8,
    "MS Sans Serif"
};
static const DLGITEM_N there_items[] = {
    { 8, 8, 204, 10, IDC_NAME, TEXT, "STATIC", "" },
    { 8, 24, 204, 10, 120, TEXT, "STATIC", "Would you like to replace the existing file" },
    { 24, 36, 188, 10, IDC_OLD, TEXT, "STATIC", "" },
    { 8, 50, 204, 10, 121, TEXT, "STATIC", "with this one?" },
    { 24, 62, 188, 10, IDC_NEW, TEXT, "STATIC", "" },
    { 8, 84, 48, 13, IDYES, BS_DEFPUSHBUTTON | WS_TABSTOP | WS_VISIBLE, "BUTTON", "&Yes" },
    { 60, 84, 48, 13, IDC_ALL, PUSH, "BUTTON", "Yes to &All" },
    { 112, 84, 48, 13, IDNO, PUSH, "BUTTON", "&No" },
    { 164, 84, 48, 13, IDCANCEL, PUSH, "BUTTON", "Cancel" },
};
static const WINFIND_N *there_is, *there_new;

static void size_and_time(HWND dlg, int id, const WINFIND_N *e)
{
    char t[64];
    wsprintf(t, "%lu bytes, modified %02d/%02d/%02d %02d:%02d", (unsigned long)e->size, (e->date >> 5) & 15,
             e->date & 31, (80 + (e->date >> 9)) % 100, e->time >> 11, (e->time >> 5) & 63);
    SetDlgItemText(dlg, id, t);
}

static BOOL CALLBACK ThereProc(HWND dlg, UINT msg, WPARAM wp, LPARAM lp)
{
    (void)lp;
    if (msg == WM_INITDIALOG) {
        char t[100];
        wsprintf(t, "This folder already contains a file called '%s'.", p98_name_of(op.to));
        SetDlgItemText(dlg, IDC_NAME, t);
        size_and_time(dlg, IDC_OLD, there_is);
        size_and_time(dlg, IDC_NEW, there_new);
        p98_center(dlg);
        return TRUE;
    }
    if (msg == WM_COMMAND && (wp == IDYES || wp == IDNO || wp == IDCANCEL || wp == IDC_ALL)) {
        EndDialog(dlg, (int)wp);
        return TRUE;
    }
    return FALSE;
}

/* a file of this name is there: may it be replaced? */
static int may_replace(const WINFIND_N *is, const WINFIND_N *with)
{
    if (op.all)
        return 1;
    there_is = is;
    there_new = with;
    SetCursor(LoadCursor(0, IDC_ARROW));
    int id = DialogBoxIndirectN(p98.inst, &there_tpl, there_items, op.dlg ? op.dlg : op.owner, ThereProc);
    if (IsWindow(op.owner))
        EnableWindow(op.owner, FALSE);
    op.looked = GetTickCount();
    SetCursor(LoadCursor(0, IDC_WAIT));
    if (id == IDC_ALL)
        op.all = 1;
    else if (id != IDYES && id != IDNO)
        op.stop = 1;
    return id == IDYES || id == IDC_ALL;
}

/* ---------------------------------------------------------------- files and directories */

/* all a directory has (path without '\' at its end) */
static WINFIND_N *list_of(const char *path, int *n)
{
    char spec[P98_PATH + 20];
    wsprintf(spec, "%s\\*.*", path);
    for (int room = 64;; room *= 4) {
        WINFIND_N *e = (WINFIND_N *)p98_alloc(sizeof(WINFIND_N) * (DWORD)room);
        if (!e)
            return NULL;
        *n = WinFindFilesN(spec, 0x37, e, room);
        if (*n < room || room >= 16384)
            return e;
        p98_free(e);
    }
}

/* op.from to op.to, their date and attributes too */
static int copy_file(const WINFIND_N *e)
{
    int ok = 1;
    HFILE in = _lopen(op.from, OF_READ);
    if (in == HFILE_ERROR)
        return failed(op.from, "it cannot be read");
    HFILE out = _lcreat(op.to, 0);
    if (out == HFILE_ERROR) {
        _lclose(in);
        return failed(op.to, "it cannot be made here. The disk may be write-protected or full");
    }
    op.size = e->size;
    op.done = 0;
    while (ok && !op.stop) {
        const char *why = NULL;
        UINT n = _lread(in, op.buf, COPY_BUF);
        if (!n)
            break;
        if (n == (UINT)HFILE_ERROR)
            why = "it cannot be read";
        else if (_lwrite(out, op.buf, n) != n)
            why = "there is not enough free space on the disk";
        ok = !why;
        if (!ok) {
            _lclose(in);
            _lclose(out);
            DeleteFileN(op.to);
            return failed(op.from, why);
        }
        op.done += n;
        breathe();
    }
    SetFileDateN(out, e->date, e->time);
    _lclose(in);
    _lclose(out);
    if (op.stop) {
        DeleteFileN(op.to);
        return 0;
    }
    SetFileAttributes(op.to, e->attr & 0x27);
    return 1;
}

static int remove_file(BYTE attr)
{
    if (attr & 7)
        SetFileAttributes(op.from, 0x20);
    return DeleteFileN(op.from) || failed(op.from, "it cannot be deleted: access is denied");
}

/* op.from is a file or a directory with all it has: to op.to (to 0:
 * deleted). 0: not all of it */
static int tree(int to, int move, int depth)
{
    WINFIND_N e, is;
    const int a = lstrlen(op.from), b = lstrlen(op.to);
    if (op.stop)
        return 0;
    if (depth > 20 || a > P98_PATH || b > P98_PATH)
        return failed(op.from, "its path is too long");
    if (!entry(op.from, &e))
        return failed(op.from, "it cannot be found");
    op.files += !(e.attr & 0x10);
    op.shown = 0;
    op.done = op.size = 0;
    breathe();
    if (op.stop)
        return 0;
    const int there = to && entry(op.to, &is);
    if (!(e.attr & 0x10)) {
        if (!to)
            return remove_file(e.attr);
        if (there) {
            if (is.attr & 0x10)
                return failed(op.to, "there is a folder with this name");
            if (!may_replace(&is, &e))
                return 0;
            if (is.attr & 7)
                SetFileAttributes(op.to, 0x20);
        }
        if (move && same_drive(op.from, op.to)) {
            if (there && !DeleteFileN(op.to))
                return failed(op.to, "the file there cannot be replaced: access is denied");
            if (MoveFileN(op.from, op.to))
                return 1;
        }
        return copy_file(&e) && (!move || remove_file(e.attr));
    }
    if (there && !(is.attr & 0x10))
        return failed(op.to, "there is a file with this name");
    if (to && !there && !CreateDirectoryN(op.to))
        return failed(op.to, "the folder cannot be made here. The disk may be write-protected or full");
    int n, ok = 1;
    WINFIND_N *l = list_of(op.from, &n);
    if (!l)
        return failed(op.from, "there is not enough memory");
    for (int i = 0; i < n && !op.stop; i++) {
        if (l[i].name[0] == '.')
            continue;
        wsprintf(op.from + a, "\\%s", l[i].name);
        if (to)
            wsprintf(op.to + b, "\\%s", l[i].name);
        ok = tree(to, move, depth + 1) && ok;
        op.from[a] = op.to[b] = 0;
    }
    p98_free(l);
    if (to && !there && (e.attr & 7))
        SetFileAttributes(op.to, e.attr & 7);
    if ((move || !to) && ok && !op.stop) {
        if (e.attr & 7)
            SetFileAttributes(op.from, 0);
        if (!RemoveDirectoryN(op.from))
            return failed(op.from, "the folder cannot be removed: access is denied");
    }
    return ok && !op.stop;
}

static DWORD size_of(char *path, int depth)
{
    WINFIND_N e;
    const int a = lstrlen(path);
    if (!entry(path, &e))
        return 0;
    if (!(e.attr & 0x10))
        return e.size;
    DWORD sum = 0;
    int n;
    WINFIND_N *l = depth < 20 && a < P98_PATH ? list_of(path, &n) : NULL;
    for (int i = 0; l && i < n; i++) {
        if (l[i].name[0] == '.')
            continue;
        if (l[i].attr & 0x10) {
            wsprintf(path + a, "\\%s", l[i].name);
            sum += size_of(path, depth + 1);
            path[a] = 0;
        } else {
            sum += l[i].size;
        }
    }
    p98_free(l);
    breathe();
    return sum;
}

/* ---------------------------------------------------------------- the Recycle Bin */

typedef struct {
    char  path[260];                /* where it was; its first byte 0: no more here */
    DWORD index, drive;
    DWORD when[2];                  /* 100 ns since 1601 */
    DWORD size;
} bin_record;
typedef struct { DWORD version, live, last, record, size; } bin_head;

static int bin_has = -1;            /* not known yet */

static int bin_drive(int d) { return p98.bin_percent > 0 && GetDriveType(d) == DRIVE_FIXED; }

static void bin_path(int d, const char *name, char *out) { wsprintf(out, "%c:\\RECYCLED\\%s", 'A' + d, name); }

static int in_bin(const char *path)
{
    char head[13];
    lstrcpyn(head, path[0] ? path + 1 : "", sizeof(head));
    return !lstrcmpi(head, ":\\RECYCLED\\") && path[12];
}

/* the bin's directory itself */
static int is_bin(const char *path)
{
    return path[0] && path[1] == ':' && !lstrcmpi(path + 2, "\\RECYCLED");
}

/* INFO2 of a drive: its records, NULL none */
static bin_record *bin_load(int d, int *n)
{
    char path[32];
    bin_head h;
    bin_record *r = NULL;
    *n = 0;
    bin_path(d, "INFO2", path);
    HFILE f = _lopen(path, OF_READ);
    if (f == HFILE_ERROR)
        return NULL;
    LONG size = _llseek(f, 0, 2);
    _llseek(f, 0, 0);
    if (size > (LONG)sizeof(h) && _lread(f, &h, sizeof(h)) == sizeof(h) && h.record == sizeof(bin_record)) {
        *n = (int)min((size - (LONG)sizeof(h)) / (LONG)sizeof(bin_record), 4096);
        r = (bin_record *)p98_alloc(sizeof(bin_record) * (DWORD)max(*n, 1));
        if (r)
            *n = (int)(_hread(f, r, *n * (LONG)sizeof(bin_record)) / (LONG)sizeof(bin_record));
        if (!r || *n < 0)
            *n = 0;
    }
    _lclose(f);
    return r;
}

static void bin_name(const bin_record *r, char *out)
{
    const char *dot = "";
    for (const char *p = p98_name_of(r->path); *p; p++)
        if (*p == '.')
            dot = p;
    wsprintf(out, "D%c%lu", 'A' + (int)r->drive, (unsigned long)r->index);
    lstrcpyn(out + lstrlen(out), dot, 5);
}

/* the record of a file in the bin, by the number in its name */
static int bin_find(const bin_record *r, int n, const char *file)
{
    DWORD k = 0;
    const char *p = p98_name_of(file) + 2;
    while (*p >= '0' && *p <= '9')
        k = k * 10 + (DWORD)(*p++ - '0');
    for (int i = 0; i < n; i++)
        if (r[i].path[0] && r[i].index == k)
            return i;
    return -1;
}

/* days since 1601-01-01 and back */
static DWORD day_number(int y, int m, int d)
{
    if (m < 3) {
        m += 12;
        y--;
    }
    return (DWORD)(365L * y + y / 4 - y / 100 + y / 400 + (153 * m - 457) / 5 + d - 584695L);
}

static void now_as_filetime(DWORD out[2])
{
    SYSTEMTIME_N t;
    GetLocalTimeN(&t);
    unsigned long long v = day_number(t.wYear, t.wMonth, t.wDay) * 86400ULL +
                           t.wHour * 3600UL + t.wMinute * 60UL + t.wSecond;
    v *= 10000000ULL;
    out[0] = (DWORD)v;
    out[1] = (DWORD)(v >> 32);
}

static void as_dos_time(const DWORD when[2], WORD *date, WORD *time)
{
    const unsigned long long v = ((unsigned long long)when[1] << 32 | when[0]) / 10000000ULL;
    const DWORD days = (DWORD)(v / 86400ULL), s = (DWORD)(v % 86400ULL);
    int y = 1601 + (int)(days / 366), m = 12;
    while (day_number(y + 1, 1, 1) <= days)
        y++;
    while (day_number(y, m, 1) > days)
        m--;
    *date = y < 1980 ? 0 : (WORD)((y - 1980) << 9 | m << 5 | (int)(days - day_number(y, m, 1) + 1));
    *time = (WORD)(s / 3600 << 11 | s / 60 % 60 << 5 | s % 60 / 2);
}

/* one more record, or (at >= 0) one there is that has no file any more */
static void bin_write(int d, const bin_record *r, int at)
{
    char path[32];
    bin_head h = { 4, 0, 0, sizeof(bin_record), 0 };
    bin_path(d, "INFO2", path);
    HFILE f = _lopen(path, OF_READWRITE);
    if (f == HFILE_ERROR) {
        if (at >= 0 || (f = _lcreat(path, 2)) == HFILE_ERROR)
            return;
        _lwrite(f, &h, sizeof(h));
    } else {
        _lread(f, &h, sizeof(h));
    }
    if (at >= 0) {
        _llseek(f, (LONG)sizeof(h) + at * (LONG)sizeof(*r), 0);
        _lwrite(f, "", 1);
        h.live -= h.live > 0;
        h.size -= min(h.size, r->size);
    } else {
        _llseek(f, 0, 2);
        _lwrite(f, r, sizeof(*r));
        h.live++;
        h.last = r->index;
        h.size += r->size;
    }
    _llseek(f, 0, 0);
    _lwrite(f, &h, sizeof(h));
    _lclose(f);
}

/* the file (its name there) is no more in the bin */
static void bin_forget(const char *real)
{
    int n, d = (real[0] | 0x20) - 'a';
    bin_record *r = bin_load(d, &n);
    int i = bin_find(r, n, real);
    if (i >= 0)
        bin_write(d, &r[i], i);
    p98_free(r);
}

/* the oldest ones go, until the others have no more than their part of the disk */
static void bin_purge(int d)
{
    int n;
    DWORD all = 0, free_b, total;
    if (!GetDiskFreeSpaceN(d + 1, &free_b, &total))
        return;
    const DWORD limit = total / 100 * (DWORD)p98.bin_percent;
    bin_record *r = bin_load(d, &n);
    for (int i = 0; i < n; i++)
        all += r[i].path[0] ? r[i].size : 0;
    for (int i = 0; i < n && all > limit && !op.stop; i++) {
        char name[20];
        if (!r[i].path[0])
            continue;
        bin_name(&r[i], name);
        bin_path(d, name, op.from);
        op.to[0] = 0;
        tree(0, 0, 0);
        bin_write(d, &r[i], i);
        all -= r[i].size;
    }
    p98_free(r);
}

/* op.from into its drive's bin */
static void recycle(void)
{
    static bin_record r;
    char dir[16], name[20], t[200];
    int n;
    const int d = (op.from[0] | 0x20) - 'a';
    DWORD free_b, total;
    WINFIND_N e;
    memset(&r, 0, sizeof(r));
    r.size = size_of(op.from, 0);
    if (GetDiskFreeSpaceN(d + 1, &free_b, &total) && r.size > total / 100 * (DWORD)p98.bin_percent) {
        wsprintf(t, "'%s' is too large for the Recycle Bin.\n\nDo you want to delete it for good?",
                 p98_name_of(op.from));
        int id = question(t, MB_YESNOCANCEL | MB_ICONQUESTION);
        if (id == IDYES)
            tree(0, 0, 0);
        else if (id != IDNO)
            op.stop = 1;
        return;
    }
    bin_path(d, "", dir);
    dir[lstrlen(dir) - 1] = 0;
    if (!p98_is_directory(dir) && CreateDirectoryN(dir))
        SetFileAttributes(dir, 6);
    bin_record *l = bin_load(d, &n);
    for (int i = 0; i < n; i++)
        r.index = max(r.index, l[i].index);
    p98_free(l);
    lstrcpy(r.path, op.from);
    r.drive = (DWORD)d;
    now_as_filetime(r.when);
    do {
        r.index++;
        bin_name(&r, name);
        bin_path(d, name, op.to);
    } while (entry(op.to, &e));
    /* a directory of which something could not be moved is there in part */
    if (tree(1, 1, 0) || entry(op.to, &e))
        bin_write(d, &r, -1);
}

/* what the bins have: how many, up to max of them */
int p98_bin_list(p98_bin_item *out, int max)
{
    int k = 0;
    for (int d = 2; d < 26 && k < max; d++) {
        char spec[32], name[20];
        int n, files;
        if (GetDriveType(d) != DRIVE_FIXED)
            continue;
        bin_record *r = bin_load(d, &n);
        if (!r)
            continue;
        bin_path(d, "", spec);
        spec[lstrlen(spec) - 1] = 0;
        WINFIND_N *e = list_of(spec, &files);
        for (int i = 0; e && i < n && k < max; i++) {
            if (!r[i].path[0])
                continue;
            bin_name(&r[i], name);
            int j = 0;
            while (j < files && lstrcmpi(e[j].name, name))
                j++;
            if (j == files)
                continue;
            p98_bin_item *b = &out[k++];
            lstrcpyn(b->path, r[i].path, sizeof(b->path));
            bin_path(d, name, b->real);
            b->size = r[i].size;
            b->attr = e[j].attr;
            as_dos_time(r[i].when, &b->date, &b->time);
        }
        p98_free(e);
        p98_free(r);
    }
    return k;
}

BOOL p98_bin_full(int look)
{
    static p98_bin_item one;
    if (look || bin_has < 0)
        bin_has = p98_bin_list(&one, 1) > 0;
    return bin_has;
}

static void bin_changed(void)
{
    const int was = bin_has;
    p98_files_changed(NULL);
    if (p98_bin_full(1) != was)
        p98_desk_changed();
}

/* files of the bin where they were */
void p98_restore(HWND owner, const char *files)
{
    if (!begin(owner, "Restoring"))
        return;
    for (const char *p = files; *p && !op.stop; p = p98_next(p)) {
        int n;
        bin_record *r = bin_load((p[0] | 0x20) - 'a', &n);
        const int i = bin_find(r, n, p);
        op.to[0] = 0;
        if (i >= 0)
            lstrcpyn(op.to, r[i].path, P98_PATH);
        p98_free(r);
        if (!op.to[0])
            continue;
        lstrcpy(op.from, p);
        for (char *s = op.to + 3; *s; s++)      /* the folder may be gone */
            if (*s == '\\') {
                *s = 0;
                if (!p98_is_directory(op.to))
                    CreateDirectoryN(op.to);
                *s = '\\';
            }
        if (tree(1, 1, 0)) {
            char dir[P98_PATH];
            bin_forget(p);
            parent_of(op.to, dir);
            p98_files_changed(dir);
        }
    }
    end();
    bin_changed();
}

void p98_empty_bin(HWND owner)
{
    p98_bin_item *l = (p98_bin_item *)p98_alloc(sizeof(p98_bin_item) * P98_MAXBIN);
    int n = l ? p98_bin_list(l, P98_MAXBIN) : 0;
    char t[100];
    p98_free(l);
    if (!n)
        return;
    if (n == 1)
        lstrcpy(t, "Are you sure you want to delete the item in the Recycle Bin?");
    else
        wsprintf(t, "Are you sure you want to delete these %d items?", n);
    if (MessageBox(owner, t, "Confirm Multiple File Delete", MB_YESNO | MB_ICONQUESTION) != IDYES ||
        !begin(owner, "Emptying"))
        return;
    for (int d = 2; d < 26 && !op.stop; d++) {
        if (GetDriveType(d) != DRIVE_FIXED)
            continue;
        bin_path(d, "", op.from);
        op.from[lstrlen(op.from) - 1] = 0;
        WINFIND_N *e = p98_is_directory(op.from) ? list_of(op.from, &n) : NULL;
        for (int i = 0; e && i < n && !op.stop; i++) {
            if (lstrcmpi(e[i].name, "INFO2") && !(e[i].name[0] == 'D' && e[i].name[1] == 'A' + d))
                continue;
            bin_path(d, e[i].name, op.from);
            op.to[0] = 0;
            tree(0, 0, 0);
        }
        p98_free(e);
    }
    end();
    bin_changed();
}

#define IDC_NOBIN   130
#define IDC_PERCENT 131
static const DLGTEMPLATE_N bin_tpl = {
    WS_POPUP | WS_CAPTION | WS_SYSMENU | DS_MODALFRAME, 6, 40, 40, 200, 80, NULL, NULL, "Recycle Bin Properties", 8,
    "MS Sans Serif"
};
static const DLGITEM_N bin_items[] = {
    { 8, 8, 184, 10, IDC_NOBIN, BS_AUTOCHECKBOX | WS_TABSTOP | WS_VISIBLE, "BUTTON",
      "&Remove files at once when they are deleted" },
    { 8, 28, 146, 10, 132, SS_LEFT | WS_VISIBLE, "STATIC", "&Maximum size, percent of each hard disk:" },
    { 158, 26, 34, 12, IDC_PERCENT, ES_LEFT | WS_BORDER | WS_TABSTOP | WS_VISIBLE, "EDIT", "" },
    { 8, 42, 184, 10, 133, TEXT, "STATIC", "When it has more, the oldest files in it are deleted." },
    { 92, 60, 48, 13, IDOK, BS_DEFPUSHBUTTON | WS_TABSTOP | WS_VISIBLE, "BUTTON", "OK" },
    { 144, 60, 48, 13, IDCANCEL, PUSH, "BUTTON", "Cancel" },
};

static BOOL CALLBACK BinProc(HWND dlg, UINT msg, WPARAM wp, LPARAM lp)
{
    (void)lp;
    if (msg == WM_INITDIALOG) {
        CheckDlgButton(dlg, IDC_NOBIN, !p98.bin_percent);
        SetDlgItemInt(dlg, IDC_PERCENT, (UINT)(p98.bin_percent ? p98.bin_percent : 10), FALSE);
        SendDlgItemMessage(dlg, IDC_PERCENT, EM_LIMITTEXT, 3, 0);
        EnableWindow(GetDlgItem(dlg, IDC_PERCENT), p98.bin_percent != 0);
        p98_center(dlg);
        return TRUE;
    }
    if (msg == WM_COMMAND && wp == IDC_NOBIN) {
        EnableWindow(GetDlgItem(dlg, IDC_PERCENT), !IsDlgButtonChecked(dlg, IDC_NOBIN));
        return TRUE;
    }
    if (msg == WM_COMMAND && (wp == IDOK || wp == IDCANCEL)) {
        if (wp == IDOK) {
            const int n = (int)GetDlgItemInt(dlg, IDC_PERCENT, NULL, FALSE);
            p98.bin_percent = IsDlgButtonChecked(dlg, IDC_NOBIN) ? 0 : max(1, min(n, 100));
            p98_save_settings();
        }
        EndDialog(dlg, (int)wp);
        return TRUE;
    }
    return FALSE;
}

void p98_bin_properties(HWND owner) { DialogBoxIndirectN(p98.inst, &bin_tpl, bin_items, owner, BinProc); }

/* ---------------------------------------------------------------- what the windows ask for */

/* to dir (with its '\'), copied or moved */
void p98_transfer(HWND owner, const char *files, const char *dir, int move)
{
    char from[P98_PATH];
    int bin = 0;
    parent_of(files, from);
    if (!begin(owner, move ? "Moving" : "Copying"))
        return;
    for (const char *p = files; *p && !op.stop; p = p98_next(p)) {
        const char *name = p98_name_of(p);
        bin_record *r = NULL;
        lstrcpy(op.from, p);
        if (in_bin(p)) {                        /* under the name it had */
            int n;
            r = bin_load((p[0] | 0x20) - 'a', &n);
            const int i = bin_find(r, n, p);
            if (i >= 0)
                name = p98_name_of(r[i].path);
            bin = 1;
        }
        if (lstrlen(dir) + lstrlen(name) >= P98_PATH) {
            failed(name, "its path is too long");
        } else if (is_in(p, dir)) {
            p98_free_name(dir, name, op.to);
            if (!move)
                tree(1, 0, 0);
        } else {
            wsprintf(op.to, "%s%s", dir, name);
            if (is_bin(p))
                failed(p, "it is the Recycle Bin");
            else if (p98_is_directory(p) && is_within(dir, p))
                failed(p, "the destination folder is a subfolder of the source folder");
            else if (tree(1, move, 0) && move && in_bin(p))
                bin_forget(p);
        }
        p98_free(r);
    }
    end();
    if (move)
        p98_files_changed(from);
    p98_files_changed(dir);
    if (bin)
        bin_changed();
}

/* into the bin, or for good; ask: a question before */
BOOL p98_delete(HWND owner, const char *files, int for_good, int ask)
{
    char t[180], dir[P98_PATH];
    const int n = count(files), from_bin = in_bin(files);
    if (!n)
        return FALSE;
    for_good = for_good || from_bin || !bin_drive((files[0] | 0x20) - 'a');
    if (ask) {
        const char *name = p98_name_of(files);
        bin_record *r = NULL;
        if (from_bin) {
            int k;
            r = bin_load((files[0] | 0x20) - 'a', &k);
            const int i = bin_find(r, k, files);
            if (i >= 0)
                name = p98_name_of(r[i].path);
        }
        if (n > 1)
            wsprintf(t, for_good ? "Are you sure you want to delete these %d items?" :
                     "Are you sure you want to send these %d items to the Recycle Bin?", n);
        else if (p98_is_directory(files))
            wsprintf(t, for_good ? "Are you sure you want to remove the folder '%s' and all its contents?" :
                     "Are you sure you want to remove the folder '%s' and move all its contents to the "
                     "Recycle Bin?", name);
        else
            wsprintf(t, for_good ? "Are you sure you want to delete '%s'?" :
                     "Are you sure you want to send '%s' to the Recycle Bin?", name);
        p98_free(r);
        if (MessageBox(owner, t, n > 1 ? "Confirm Multiple File Delete" : "Confirm File Delete",
                       MB_YESNO | MB_ICONQUESTION) != IDYES)
            return FALSE;
    }
    if (!begin(owner, for_good ? "Deleting" : "Recycling"))
        return FALSE;
    parent_of(files, dir);
    for (const char *p = files; *p && !op.stop; p = p98_next(p)) {
        lstrcpy(op.from, p);
        op.to[0] = 0;
        if (is_bin(p))
            failed(p, "it is the Recycle Bin");
        else if (!for_good)
            recycle();
        else if (tree(0, 0, 0) && from_bin)
            bin_forget(p);
    }
    if (!for_good)
        bin_purge((files[0] | 0x20) - 'a');
    const int ok = !op.stop;
    end();
    if (!from_bin)
        p98_files_changed(dir);
    if (from_bin || !for_good)
        bin_changed();
    return ok;
}

/* the files for a program: what shortcuts among them are for, not they
 * themselves; to be freed */
static char *resolved(const char *files)
{
    char *out = files ? (char *)p98_alloc((DWORD)count(files) * (P98_PATH + 2) + 1) : NULL;
    p98_link l;
    int at = 0;
    for (; out && *files; files = p98_next(files)) {
        lstrcpy(out + at, p98_is_link(files) && p98_link_read(files, &l) && !l.args[0] ? l.target : files);
        at += lstrlen(out + at) + 1;
    }
    return out;
}

/* a program with files, one on whose icon they were dropped */
static void run_with(HWND owner, const char *cmd, const char *files)
{
    char line[200];
    if (p98_is_link(cmd)) {
        p98_link_run(owner, cmd, files);
        return;
    }
    lstrcpyn(line, cmd, sizeof(line));
    if (p98_add_files(owner, line, files))
        pm_run(owner, line, 0);
}

/* the names after a command line; 0: it is too long, said */
BOOL p98_add_files(HWND owner, char *line, const char *files)
{
    for (; files && *files; files = p98_next(files)) {
        if (lstrlen(line) + lstrlen(files) + 1 > 126) {
            MessageBox(owner, "These are too many files for one command line.", P98_TITLE,
                       MB_OK | MB_ICONEXCLAMATION);
            return FALSE;
        }
        wsprintf(line + lstrlen(line), " %s", files);
    }
    return TRUE;
}

/* ---------------------------------------------------------------- Cut, Copy, Paste */

static char *clip;
static int   clip_cut;

/* the list is the clipboard's from now on */
void p98_clip_set(char *files, int cut)
{
    p98_free(clip);
    clip = files;
    clip_cut = cut;
}

BOOL p98_clip_there(void) { return clip != NULL; }

void p98_paste(HWND owner, const char *dir)
{
    if (!clip || op.busy)
        return;
    char *files = clip;
    const int cut = clip_cut;
    if (cut)
        clip = NULL;
    p98_transfer(owner, files, dir, cut);
    if (cut)
        p98_free(files);
}

/* links to the files, in a folder (dir) or on the desktop (NULL) */
void p98_link_files(HWND owner, const char *files, const char *dir, int x, int y)
{
    for (; *files; files = p98_next(files)) {
        char cmd[P98_PATH + 2], name[40];
        lstrcpyn(cmd, files, P98_PATH);
        lstrcpyn(name, p98_name_of(files), sizeof(name));
        if (name[0])
            AnsiLower(name + 1);
        if (p98_is_directory(cmd)) {
            if (cmd[lstrlen(cmd) - 1] != '\\')
                lstrcat(cmd, "\\");
        } else if (p98_is_link(cmd) && !dir) {
            p98_link_command(cmd, cmd, sizeof(cmd));
            name[lstrlen(name) - 4] = 0;
        } else {
            GetAppInfoN(cmd, name, 32);
        }
        if (!(dir ? p98_link_make(owner, dir, name, cmd) : p98_desk_add_at(name, cmd, x, y)))
            break;
    }
    if (dir)
        p98_files_changed(dir);
}

void p98_paste_links(HWND owner, const char *dir, int x, int y)
{
    if (clip)
        p98_link_files(owner, clip, dir, x, y);
}

/* ---------------------------------------------------------------- dragging */

enum { E_NONE, E_MOVE, E_COPY, E_LINK };

/* the pointers: 'X' black, 'o' white; the arrow with what is dropped, a
 * plus or a small arrow; the barred circle */
static const char *const arrow[] = {
    "X", "XX", "XoX", "XooX", "XoooX", "XooooX", "XoooooX", "XooooooX", "XoooooooX", "XooooooooX",
    "XoooooXXXXX", "XooXooX", "XoX XooX", "XX  XooX", "X    XooX", "     XooX", "      XooX", "      XooX",
    "       XX",
};
static const char *const sheet[] = {
    "X X X X X X X", "             ", "X           X", "             ", "X           X", "             ",
    "X X X X X X X",
};
static const char *const plus[] = {
    "XXXXXXXXXXX", "XoooooooooX", "XooooXooooX", "XooooXooooX", "XooXXXXXooX", "XooooXooooX", "XooooXooooX",
    "XoooooooooX", "XXXXXXXXXXX",
};
static const char *const bent[] = {
    "XXXXXXXXXXX", "XoooooooooX", "XoooXXXXXoX", "XoooooXXXoX", "XooooXXXXoX", "XoooXXoXooX", "XooXXoooooX",
    "XooXooooooX", "XXXXXXXXXXX",
};
static const char *const barred[] = {
    "      XXXXXXXX", "    XXXXXXXXXXXX", "   XXXX      XXXX", "  XXX          XXX", " XXXXX          XXX",
    " XXXXXX         XXX", "XXX  XXX         XXX", "XXX   XXX        XXX", "XX     XXX        XX",
    "XX      XXX       XX", "XX       XXX      XX", "XX        XXX     XX", "XXX        XXX   XXX",
    "XXX         XXX  XXX", " XXX         XXXXXX", " XXX          XXXXX", "  XXX          XXX", "   XXXX      XXXX",
    "    XXXXXXXXXXXX", "      XXXXXXXX",
};

static void stamp(BYTE *and_m, BYTE *xor_m, const char *const *rows, int n, int x0, int y0)
{
    for (int y = 0; y < n; y++)
        for (int x = 0; rows[y][x]; x++) {
            const int X = x + x0, Y = y + y0;
            const BYTE bit = (BYTE)(0x80 >> (X & 7));
            if (rows[y][x] == ' ' || X > 31 || Y > 31)
                continue;
            and_m[Y * 4 + X / 8] &= (BYTE)~bit;
            if (rows[y][x] == 'o')
                xor_m[Y * 4 + X / 8] |= bit;
            else
                xor_m[Y * 4 + X / 8] &= (BYTE)~bit;
        }
}

#define ROWS(a) a, (int)(sizeof(a) / sizeof(a[0]))
static HCURSOR pointer(int e)
{
    static HCURSOR made[4];
    if (!made[e]) {
        BYTE and_m[128], xor_m[128];
        memset(and_m, 0xFF, sizeof(and_m));
        memset(xor_m, 0, sizeof(xor_m));
        if (e == E_NONE) {
            stamp(and_m, xor_m, ROWS(barred), 6, 6);
        } else {
            stamp(and_m, xor_m, ROWS(sheet), 11, 19);
            stamp(and_m, xor_m, ROWS(arrow), 0, 0);
            if (e == E_COPY)
                stamp(and_m, xor_m, ROWS(plus), 14, 10);
            else if (e == E_LINK)
                stamp(and_m, xor_m, ROWS(bent), 14, 10);
        }
        made[e] = CreateCursor(p98.inst, e == E_NONE ? 15 : 0, e == E_NONE ? 15 : 0, 32, 32, and_m, xor_m);
    }
    return made[e] ? made[e] : LoadCursor(0, IDC_ARROW);
}

/* what is under the mouse */
static void find_target(p98_drop *t)
{
    POINT p;
    memset(t, 0, sizeof(*t));
    t->item = -1;
    GetCursorPos(&p);
    t->x = p.x;
    t->y = p.y;
    HWND h = WindowFromPoint(p);
    t->h = h;
    if (h == p98.bar) {
        p98_bar_dragged(p.x, p.y);
    } else if (h && h == p98.desk) {
        p98_desk_target(t);
    } else if (!p98_fold_target(t)) {
        t->h = DropTargetN(p.x, p.y);
        if (t->h)
            t->kind = DROP_WINDOW;
    }
}

/* the files that are dragged: an item's, if it is only a file's name */
static const char *files_of(const p98_drag *d)
{
    static char one[P98_PATH + 2];
    if (d->files || !d->item)
        return d->files;
    const char *cmd = d->item->cmd;
    int n = lstrlen(cmd);
    if (cmd[0] == ':' || strchr(cmd, ' ') || n >= P98_PATH)
        return NULL;
    memset(one, 0, sizeof(one));
    if (cmd[1] == ':')
        lstrcpy(one, cmd);
    else
        pm_program_path(cmd, one, P98_PATH);
    n = lstrlen(one);
    if (n > 3 && one[n - 1] == '\\')
        one[n - 1] = 0;
    WINFIND_N e;
    return entry(one, &e) ? one : NULL;
}

static int effect(const p98_drag *d, const p98_drop *t)
{
    const int ctrl = GetAsyncKeyState(VK_CONTROL) < 0, shift = GetAsyncKeyState(VK_SHIFT) < 0;
    const char *files = files_of(d);
    switch (t->kind) {
    case DROP_DIR:
        if (!d->files || (ctrl && shift))
            return E_LINK;
        for (const char *p = d->files; *p; p = p98_next(p))
            if (p98_is_directory(p) && is_within(t->path, p))
                return E_NONE;
        if (ctrl)
            return E_COPY;
        if (is_in(d->files, t->path))
            return d->right ? E_MOVE : E_NONE;
        return shift || in_bin(d->files) || same_drive(d->files, t->path) ? E_MOVE : E_COPY;
    case DROP_RUN:
    case DROP_WINDOW:
        return files ? E_COPY : E_NONE;
    case DROP_BIN:
        return (d->files && !in_bin(d->files)) || d->remove ? E_MOVE : E_NONE;
    case DROP_GROUP:
        if (d->group && !ctrl)
            return E_MOVE;
        return d->files && in_bin(d->files) ? E_NONE : E_LINK;
    case DROP_DESK:
        return d->files && in_bin(d->files) ? E_NONE : E_LINK;
    }
    return E_NONE;
}

/* the mouse moved with it, or a key was pressed */
void p98_drag_over(const p98_drag *d)
{
    p98_drop t;
    find_target(&t);
    const int e = effect(d, &t);
    p98_fold_mark(e ? t.h : 0, t.item);
    p98_desk_mark(e && t.h == p98.desk ? t.item : -1);
    SetCursor(t.kind == DROP_HERE ? LoadCursor(0, IDC_ARROW) : pointer(e));
}

void p98_drag_end(void)
{
    p98_fold_mark(0, -1);
    p98_desk_mark(-1);
    SetCursor(LoadCursor(0, IDC_ARROW));
}

static int ask_effect(const p98_drag *d, const p98_drop *t, HWND owner)
{
    HMENU m = CreatePopupMenu();
    if (d->files) {
        AppendMenu(m, is_in(d->files, t->path) ? MF_STRING | MF_GRAYED : MF_STRING, E_MOVE, "&Move Here");
        AppendMenu(m, MF_STRING, E_COPY, "&Copy Here");
    }
    AppendMenu(m, MF_STRING, E_LINK, "Create &Shortcut(s) Here");
    AppendMenu(m, MF_SEPARATOR, 0, NULL);
    AppendMenu(m, MF_STRING, 10, "Cancel");
    int id = TrackPopupMenu(m, TPM_RIGHTBUTTON | TPM_RETURNCMD, t->x, t->y, 0, owner, NULL);
    DestroyMenu(m);
    return id == 10 ? E_NONE : id;
}

/* it is let go: where, with what comes of it */
int p98_drag_drop(HWND owner, const p98_drag *d)
{
    p98_drop t;
    find_target(&t);
    int e = effect(d, &t);
    p98_drag_end();
    if (e && d->right && t.kind == DROP_DIR)
        e = ask_effect(d, &t, owner);
    if (!e)
        return t.kind;
    switch (t.kind) {
    case DROP_DIR:
        if (e != E_LINK)
            p98_transfer(owner, d->files, t.path, e == E_MOVE);
        else if (d->files)
            p98_link_files(owner, d->files, t.path, 0, 0);
        else if (p98_link_make(owner, t.path, d->item->desc, d->item->cmd))
            p98_files_changed(t.path);
        break;
    case DROP_RUN:
    case DROP_WINDOW: {
        char *files = resolved(files_of(d));
        if (files && t.kind == DROP_RUN)
            run_with(owner, t.path, files);
        else if (files)
            DropFilesN(t.h, t.x, t.y, files);
        p98_free(files);
        break;
    }
    case DROP_BIN:
        if (d->files)
            p98_delete(owner, d->files, 0, 0);
        else
            d->remove();
        break;
    case DROP_DESK:
        if (d->files)
            p98_link_files(owner, d->files, NULL, t.x, t.y);
        else
            p98_desk_add_at(d->item->desc, d->item->cmd, t.x, t.y);
        break;
    case DROP_GROUP: {
        int g = pm_group_named(t.path);
        if (g < 0)
            break;
        const char *p = d->files;
        do {
            pm_group *gr = &pm_groups[g];
            pm_item it;
            memset(&it, 0, sizeof(it));
            if (d->files) {
                if (lstrlen(p) >= (int)sizeof(it.cmd))
                    break;
                lstrcpy(it.cmd, p);
                lstrcpyn(it.desc, p98_name_of(p), sizeof(it.desc));
                GetAppInfoN(p, it.desc, sizeof(it.desc));
                p = p98_next(p);
            } else {
                lstrcpy(it.desc, d->item->desc);
                lstrcpy(it.cmd, d->item->cmd);
            }
            if (gr->n >= MAXITEMS) {
                MessageBox(owner, "There are too many items in this group.", P98_TITLE,
                           MB_OK | MB_ICONEXCLAMATION);
                break;
            }
            gr->it[gr->n++] = it;
        } while (d->files && *p);
        if (e == E_MOVE)
            d->remove();
        pm_items_changed(&pm_groups[g]);
        break;
    }
    }
    return t.kind;
}
