/*
 * p98link.c - PROG98's shortcuts in files: .LNK as Windows 95 writes them
 * (the "Shell Link Binary File Format"): the program, its arguments, the
 * directory it starts in, how its window is shown, the icon.
 *
 * The target is read from the link's LinkInfo, a local path there; its item
 * list, which has the shell's own names for places, is not used.
 *
 * Copyright (c) 2026 murm386 contributors. MIT License.
 */
#include <string.h>
#include "windows.h"
#include "prog98.h"

/* LinkFlags */
#define HAS_ID_LIST     0x01
#define HAS_LINK_INFO   0x02
#define HAS_NAME        0x04
#define HAS_RELATIVE    0x08
#define HAS_WORK_DIR    0x10
#define HAS_ARGUMENTS   0x20
#define HAS_ICON        0x40
#define IS_UNICODE      0x80

#define HEAD            0x4C
#define MAX_LINK        8192            /* longer ones are not read */

static const BYTE clsid[16] = { 0x01, 0x14, 0x02, 0, 0, 0, 0, 0, 0xC0, 0, 0, 0, 0, 0, 0, 0x46 };

static WORD  rd16(const BYTE *p) { return (WORD)(p[0] | p[1] << 8); }
static DWORD rd32(const BYTE *p) { return rd16(p) | (DWORD)rd16(p + 2) << 16; }
static void  wr16(BYTE *p, WORD v) { p[0] = (BYTE)v; p[1] = (BYTE)(v >> 8); }
static void  wr32(BYTE *p, DWORD v) { wr16(p, (WORD)v); wr16(p + 2, (WORD)(v >> 16)); }

BOOL p98_is_link(const char *file)
{
    const int n = lstrlen(file);
    return n > 4 && !lstrcmpi(file + n - 4, ".LNK");
}

/* ---------------------------------------------------------------- reading, writing */

/* a string within b, up to its end */
static void string_at(const BYTE *b, DWORD size, DWORD at, char *out, int room)
{
    int n = lstrlen(out);
    while (at < size && b[at] && n < room - 1)
        out[n++] = (char)b[at++];
    out[n] = 0;
}

/* LinkInfo: the path on a local disk */
static void read_info(const BYTE *b, DWORD size, char *path, int room)
{
    if (size < 0x1C || !(rd32(b + 8) & 1))
        return;
    string_at(b, size, rd32(b + 16), path, room);
    string_at(b, size, rd32(b + 24), path, room);
}

/* one of StringData: where the next one is, 0 the file is damaged */
static DWORD read_string(const BYTE *b, DWORD size, DWORD at, int wide, char *out, int room)
{
    if (!at || at + 2 > size)
        return 0;
    const DWORD n = rd16(b + at), end = at + 2 + (wide ? 2 * n : n);
    if (end > size)
        return 0;
    at += 2;
    for (DWORD i = 0; out && i < n && (int)i < room - 1; i++) {
        const WORD c = wide ? rd16(b + at + 2 * i) : b[at + i];
        out[i] = c < 256 ? (char)c : '?';
        out[i + 1] = 0;
    }
    return end;
}

BOOL p98_link_read(const char *path, p98_link *l)
{
    memset(l, 0, sizeof(*l));
    HFILE f = _lopen(path, OF_READ);
    if (f == HFILE_ERROR)
        return FALSE;
    const LONG size = _llseek(f, 0, 2);
    BYTE *b = size >= HEAD && size <= MAX_LINK ? (BYTE *)p98_alloc((DWORD)size) : NULL;
    _llseek(f, 0, 0);
    int ok = b && _hread(f, b, size) == size && rd32(b) == HEAD && !memcmp(b + 4, clsid, sizeof(clsid));
    _lclose(f);
    if (ok) {
        const DWORD flags = rd32(b + 20), n = (DWORD)size;
        const int wide = (flags & IS_UNICODE) != 0;
        DWORD at = HEAD;
        l->icon_index = (int)rd32(b + 56);
        l->show = rd16(b + 60);
        l->hotkey = rd16(b + 64);
        if (flags & HAS_ID_LIST)
            at = at + 2 <= n ? at + 2 + rd16(b + at) : n;
        if ((flags & HAS_LINK_INFO) && at + 4 <= n) {
            const DWORD len = rd32(b + at);
            if (len <= n - at)
                read_info(b + at, len, l->target, sizeof(l->target));
            at = len <= n - at ? at + len : n;
        }
        if (flags & HAS_NAME)
            at = read_string(b, n, at, wide, l->desc, sizeof(l->desc));
        if (flags & HAS_RELATIVE)
            at = read_string(b, n, at, wide, NULL, 0);
        if (flags & HAS_WORK_DIR)
            at = read_string(b, n, at, wide, l->dir, sizeof(l->dir));
        if (flags & HAS_ARGUMENTS)
            at = read_string(b, n, at, wide, l->args, sizeof(l->args));
        if (flags & HAS_ICON)
            read_string(b, n, at, wide, l->icon, sizeof(l->icon));
        ok = l->target[0] != 0;
    }
    p98_free(b);
    return ok;
}

static int put_string(BYTE *b, int at, const char *s)
{
    const int n = lstrlen(s);
    if (!n)
        return at;
    wr16(b + at, (WORD)n);
    memcpy(b + at + 2, s, (size_t)n);
    return at + 2 + n;
}

BOOL p98_link_write(const char *path, const p98_link *l)
{
    BYTE b[HEAD + 0x1C + 0x11 + P98_PATH + 4 + sizeof(p98_link) + 8];
    const DWORD attr = GetFileAttributes(l->target);
    DWORD flags = HAS_LINK_INFO;
    memset(b, 0, sizeof(b));
    wr32(b, HEAD);
    memcpy(b + 4, clsid, sizeof(clsid));
    wr32(b + 24, attr == 0xFFFFFFFFUL ? 0 : attr);
    wr32(b + 56, (DWORD)l->icon_index);
    wr32(b + 60, l->show ? l->show : SW_SHOWNORMAL);
    wr16(b + 64, l->hotkey);
    /* LinkInfo: a VolumeID without a name, the path, no suffix */
    BYTE *i = b + HEAD;
    const DWORD vol = 0x1C, base = vol + 0x11, n = (DWORD)lstrlen(l->target);
    wr32(i, base + n + 2);
    wr32(i + 4, vol);
    wr32(i + 8, 1);
    wr32(i + 12, vol);
    wr32(i + 16, base);
    wr32(i + 24, base + n + 1);
    wr32(i + vol, 0x11);
    wr32(i + vol + 4, GetDriveType((l->target[0] | 0x20) - 'a') == DRIVE_REMOVABLE ? DRIVE_REMOVABLE : DRIVE_FIXED);
    wr32(i + vol + 12, 0x10);
    memcpy(i + base, l->target, n);
    int at = HEAD + (int)(base + n + 2);
    flags |= (l->desc[0] ? HAS_NAME : 0) | (l->dir[0] ? HAS_WORK_DIR : 0) | (l->args[0] ? HAS_ARGUMENTS : 0) |
             (l->icon[0] ? HAS_ICON : 0);
    at = put_string(b, at, l->desc);
    at = put_string(b, at, l->dir);
    at = put_string(b, at, l->args);
    at = put_string(b, at, l->icon);
    wr32(b + 20, flags);
    at += 4;                            /* the end of ExtraData */
    HFILE f = _lcreat(path, 0);
    if (f == HFILE_ERROR)
        return FALSE;
    const int ok = _lwrite(f, b, (UINT)at) == (UINT)at;
    return _lclose(f) == 0 && ok;
}

/* ---------------------------------------------------------------- made, run */

/* a command line's program and arguments as a link's target; 0: too long */
static int set_command(p98_link *l, const char *cmd)
{
    char path[160];
    int n = 0;
    while (*cmd == ' ')
        cmd++;
    while (cmd[n] && cmd[n] != ' ')
        n++;
    if (cmd[0] == ':') {                /* a folder of PROG98's own */
        pm_program_path("PROG98.EXE", path, sizeof(path));
    } else {
        lstrcpyn(path, cmd, min(n + 1, (int)sizeof(path)));
        if (p98_is_directory(path)) {
            const int k = lstrlen(path);
            if (k > 3 && path[k - 1] == '\\')
                path[k - 1] = 0;
        } else {
            pm_program_path(cmd, path, sizeof(path));
        }
        cmd += n;
        while (*cmd == ' ')
            cmd++;
    }
    if (lstrlen(path) >= P98_PATH || lstrlen(cmd) >= (int)sizeof(l->args))
        return 0;
    lstrcpy(l->target, path);
    AnsiUpper(l->target);
    for (char *p = l->target; *p; p++)
        if (*p == '/')
            *p = '\\';
    lstrcpy(l->args, cmd);
    return 1;
}

/* the directory of a program */
static void own_dir(const char *file, char *out)
{
    int n = (int)(p98_name_of(file) - file);
    if (n > 3)
        n--;
    lstrcpyn(out, file, min(n + 1, P98_PATH));
}

/* NAME.LNK in a folder for a command line */
BOOL p98_link_make(HWND owner, const char *dir, const char *name, const char *cmd)
{
    p98_link l;
    char file[16], path[P98_PATH + 16];
    int n = 0;
    memset(&l, 0, sizeof(l));
    if (!set_command(&l, cmd) || lstrlen(dir) + 13 > P98_PATH) {
        MessageBox(owner, "The shortcut cannot be made: its path is too long.", P98_TITLE, MB_OK | MB_ICONEXCLAMATION);
        return FALSE;
    }
    lstrcpyn(l.desc, name, sizeof(l.desc));
    if (p98_is_program(l.target))
        own_dir(l.target, l.dir);
    l.show = SW_SHOWNORMAL;
    /* a name of DOS out of "Disk (C:)" */
    for (const char *p = name; *p && *p != '.' && n < 8; p++)
        if (!strchr(" \\/:*?\"<>|,;+=[]()", *p) && (BYTE)*p > ' ')
            file[n++] = *p;
    file[n] = 0;
    lstrcpy(file + n, n ? ".LNK" : "LINK.LNK");
    AnsiUpper(file);
    p98_free_name(dir, file, path);
    if (p98_link_write(path, &l))
        return TRUE;
    MessageBox(owner, "The shortcut cannot be made here. The disk may be write-protected or full.", P98_TITLE,
               MB_OK | MB_ICONSTOP);
    return FALSE;
}

static int damaged(HWND owner, const char *path)
{
    char t[160];
    wsprintf(t, "'%s' is not a valid shortcut.", p98_name_of(path));
    MessageBox(owner, t, P98_TITLE, MB_OK | MB_ICONSTOP);
    return 0;
}

BOOL p98_link_command(const char *path, char *cmd, int size)
{
    p98_link l;
    char t[P98_PATH + 2 + sizeof(l.args)];
    if (!p98_link_read(path, &l))
        return FALSE;
    lstrcpy(t, l.target);
    if (p98_is_directory(t)) {
        if (t[lstrlen(t) - 1] != '\\')
            lstrcat(t, "\\");
    } else if (l.args[0]) {
        lstrcat(t, " ");
        lstrcat(t, l.args);
    }
    lstrcpyn(cmd, t, size);
    return lstrlen(t) < size;
}

void p98_link_run(HWND owner, const char *path, const char *files)
{
    static int depth;
    p98_link l;
    char t[P98_PATH + 2 + sizeof(l.args) + 60];
    if (!p98_link_read(path, &l)) {
        damaged(owner, path);
        return;
    }
    if (p98_is_directory(l.target)) {
        if (p98.bar) {
            p98_open_folder(FOLD_DIR, l.target);
        } else {                        /* there is no PROG98 but for this link */
            wsprintf(t, "WINFILE.EXE %s", l.target);
            pm_run(owner, t, 0);
        }
        return;
    }
    if (GetFileAttributes(l.target) == 0xFFFFFFFFUL) {
        wsprintf(t, "The item this shortcut is for is not there:\n%s", l.target);
        MessageBox(owner, t, "Problem with Shortcut", MB_OK | MB_ICONEXCLAMATION);
        return;
    }
    if (p98_is_link(l.target)) {        /* a shortcut to a shortcut */
        if (depth < 4) {
            depth++;
            p98_link_run(owner, l.target, files);
            depth--;
        }
        return;
    }
    if (l.args[0] == ':' && p98.bar && !lstrcmpi(p98_name_of(l.target), "PROG98.EXE")) {
        p98_run(owner, l.args);
        return;
    }
    wsprintf(t, l.args[0] ? "%s %s" : "%s", l.target, l.args);
    if (!p98_add_files(owner, t, files))
        return;
    const UINT show = l.show == SW_SHOWMAXIMIZED ? SW_SHOWMAXIMIZED :
                      l.show == SW_SHOWMINNOACTIVE || l.show == SW_SHOWMINIMIZED || l.show == SW_MINIMIZE ?
                      SW_SHOWMINNOACTIVE : SW_SHOWNORMAL;
    if (pm_run_in(owner, t, show, l.dir) && !l.args[0] && !p98_is_program(l.target))
        p98_doc_opened(l.target);
}

HICON p98_link_icon(const char *path, int *own)
{
    p98_link l;
    HICON h = 0;
    *own = ICO_DOCUMENT;
    if (!p98_link_read(path, &l))
        return 0;
    if (l.icon[0])
        h = ExtractIconExN(l.icon, max(l.icon_index, 0));
    if (h)
        return h;
    if (p98_is_directory(l.target))
        *own = ICO_FOLDER;
    else if (l.args[0] == ':')
        *own = !lstrcmpi(l.args, "::computer") ? ICO_COMPUTER : !lstrcmpi(l.args, "::recycled") ? ICO_BIN :
               ICO_PROGRAMS;
    else if (p98_is_program(l.target)) {
        *own = ICO_PROGRAM;
        h = ExtractIconN(l.target);
    }
    return h;
}

/* ---------------------------------------------------------------- Properties */

#define IDC_TARGET  101
#define IDC_DIR     102
#define IDC_SHOW    103
#define IDC_FIND    104
#define IDC_NAME    105
#define IDC_TYPE    106
#define IDC_PICTURE 107

#define TEXT (SS_LEFT | SS_NOPREFIX | WS_VISIBLE)
#define FIELD (ES_LEFT | ES_AUTOHSCROLL | WS_BORDER | WS_TABSTOP | WS_VISIBLE)
#define PUSH (BS_PUSHBUTTON | WS_TABSTOP | WS_VISIBLE)
static const DLGTEMPLATE_N link_tpl = {
    WS_POPUP | WS_CAPTION | WS_SYSMENU | DS_MODALFRAME, 13, 40, 30, 200, 134, NULL, NULL, "", 8, "MS Sans Serif"
};
static const DLGITEM_N link_items[] = {
    { 8, 8, 16, 16, IDC_PICTURE, SS_ICON | WS_VISIBLE, "STATIC", "" },
    { 36, 12, 156, 10, IDC_NAME, TEXT, "STATIC", "" },
    { 8, 34, 46, 10, 110, TEXT, "STATIC", "Target type:" },
    { 56, 34, 136, 10, IDC_TYPE, TEXT, "STATIC", "" },
    { 8, 50, 46, 10, 111, SS_LEFT | WS_VISIBLE, "STATIC", "&Target:" },
    { 56, 48, 136, 12, IDC_TARGET, FIELD, "EDIT", "" },
    { 8, 66, 46, 10, 112, SS_LEFT | WS_VISIBLE, "STATIC", "&Start in:" },
    { 56, 64, 136, 12, IDC_DIR, FIELD, "EDIT", "" },
    { 8, 82, 46, 10, 113, SS_LEFT | WS_VISIBLE, "STATIC", "&Run:" },
    { 56, 80, 136, 50, IDC_SHOW, CBS_DROPDOWNLIST | WS_VSCROLL | WS_TABSTOP | WS_VISIBLE, "COMBOBOX", "" },
    { 8, 114, 60, 13, IDC_FIND, PUSH, "BUTTON", "&Find Target..." },
    { 92, 114, 48, 13, IDOK, BS_DEFPUSHBUTTON | WS_TABSTOP | WS_VISIBLE, "BUTTON", "OK" },
    { 144, 114, 48, 13, IDCANCEL, PUSH, "BUTTON", "Cancel" },
};
static struct { const char *path; p98_link l; HICON icon; } props;

static BOOL CALLBACK LinkProc(HWND dlg, UINT msg, WPARAM wp, LPARAM lp)
{
    static const char *const shown[] = { "Normal window", "Minimized", "Maximized" };
    p98_link *l = &props.l;
    char t[P98_PATH + 2 + sizeof(l->args)];
    int own;
    (void)lp;
    if (msg == WM_INITDIALOG) {
        props.icon = p98_link_icon(props.path, &own);
        SendDlgItemMessage(dlg, IDC_PICTURE, STM_SETICON, props.icon ? props.icon : p98_own_icon(own), 0);
        lstrcpyn(t, p98_name_of(props.path), sizeof(t));
        AnsiLower(t + 1);
        SetDlgItemText(dlg, IDC_NAME, t);
        lstrcat(t, " Properties");
        SetWindowText(dlg, t);
        SetDlgItemText(dlg, IDC_TYPE, p98_is_directory(l->target) ? "File Folder" :
                       p98_is_program(l->target) ? "Application" : "Document");
        wsprintf(t, l->args[0] ? "%s %s" : "%s", l->target, l->args);
        SetDlgItemText(dlg, IDC_TARGET, t);
        SetDlgItemText(dlg, IDC_DIR, l->dir);
        for (int i = 0; i < 3; i++)
            SendDlgItemMessage(dlg, IDC_SHOW, CB_ADDSTRING, 0, (LPARAM)shown[i]);
        SendDlgItemMessage(dlg, IDC_SHOW, CB_SETCURSEL,
                           l->show == SW_SHOWMAXIMIZED ? 2 : l->show == SW_SHOWMINNOACTIVE ? 1 : 0, 0);
        p98_center(dlg);
        return TRUE;
    }
    if (msg != WM_COMMAND)
        return FALSE;
    if (wp == IDC_FIND || wp == IDCANCEL) {
        EndDialog(dlg, (int)wp);
        return TRUE;
    }
    if (wp != IDOK)
        return FALSE;
    GetDlgItemText(dlg, IDC_TARGET, t, sizeof(t));
    if (!set_command(l, t) ||
        (!p98_is_directory(l->target) && GetFileAttributes(l->target) == 0xFFFFFFFFUL)) {
        MessageBox(dlg, "The program or file named in Target is not there.", P98_TITLE,
                   MB_OK | MB_ICONEXCLAMATION);
        SetFocus(GetDlgItem(dlg, IDC_TARGET));
        return TRUE;
    }
    GetDlgItemText(dlg, IDC_DIR, l->dir, sizeof(l->dir));
    AnsiUpper(l->dir);
    if (l->dir[0] && !p98_is_directory(l->dir)) {
        MessageBox(dlg, "The folder named in Start in is not there.", P98_TITLE, MB_OK | MB_ICONEXCLAMATION);
        SetFocus(GetDlgItem(dlg, IDC_DIR));
        return TRUE;
    }
    own = (int)SendDlgItemMessage(dlg, IDC_SHOW, CB_GETCURSEL, 0, 0);
    l->show = own == 2 ? SW_SHOWMAXIMIZED : own == 1 ? SW_SHOWMINNOACTIVE : SW_SHOWNORMAL;
    if (!p98_link_write(props.path, l))
        MessageBox(dlg, "The shortcut cannot be changed: access is denied.", P98_TITLE, MB_OK | MB_ICONSTOP);
    EndDialog(dlg, IDOK);
    return TRUE;
}

void p98_link_properties(HWND owner, const char *path)
{
    if (!p98_link_read(path, &props.l)) {
        damaged(owner, path);
        return;
    }
    props.path = path;
    props.icon = 0;
    const int id = DialogBoxIndirectN(p98.inst, &link_tpl, link_items, owner, LinkProc);
    if (props.icon)
        DestroyIcon(props.icon);
    if (id == IDC_FIND) {
        char dir[P98_PATH];
        own_dir(props.l.target, dir);
        p98_open_folder(FOLD_DIR, dir);
    }
}
