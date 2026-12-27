/*
 * pmgroup.c - the program groups of PROGMAN.INI (pmgroup.h): the file, the
 * programs' icons and names, the dialogs, and the DDE server PROGMAN. What
 * is said of them in progman.c holds for both shells.
 *
 * Copyright (c) 2026 murm386 contributors. MIT License.
 */
#include <string.h>
#include "pmgroup.h"
#include "ddeml.h"

#define IDC_DESC    201
#define IDC_CMD     202
#define IDC_MIN     203

pm_group pm_groups[MAXGROUPS];
int      pm_ngroups;
static int saved_groups;
static const pm_shell *shell;
static HINSTANCE hinst;

static struct {
    HINSTANCE lib;
    DWORD inst;
    HSZ name, groups;                   /* PROGMAN (service and topic), Groups */
    DDEGETDATA get_data;
    DDECREATEDATAHANDLE create_data;
    int current;                        /* the group AddItem goes to */
} dde = { 0, 0, 0, 0, NULL, NULL, -1 };

void pm_init(const pm_shell *s, HINSTANCE inst)
{
    shell = s;
    hinst = inst;
}

/* ---------------------------------------------------------------- PROGMAN.INI */

static void split_item(const char *v, pm_item *it)
{
    int i = 0;
    while (v[i] && v[i] != ',' && i < (int)sizeof(it->desc) - 1) {
        it->desc[i] = v[i];
        i++;
    }
    it->desc[i] = 0;
    while (v[i] && v[i] != ',')
        i++;
    if (v[i] == ',')
        i++;
    while (v[i] == ' ')
        i++;
    lstrcpyn(it->cmd, v + i, sizeof(it->cmd));
}

int pm_numbers(const char *s, int *v, int max)
{
    int k = 0;
    while (*s && k < max) {
        while (*s == ' ')
            s++;
        int neg = *s == '-', n = 0;
        if (neg)
            s++;
        if (*s < '0' || *s > '9')
            break;
        while (*s >= '0' && *s <= '9')
            n = n * 10 + (*s++ - '0');
        v[k++] = neg ? -n : n;
    }
    return k;
}

void pm_load(void)
{
    char sec[16], key[16], val[128];
    pm_ngroups = 0;
    for (int g = 0; g < MAXGROUPS; g++) {
        wsprintf(sec, "Group%d", g + 1);
        if (!GetPrivateProfileString(sec, "Name", "", val, sizeof(val), INI))
            break;
        pm_group *gr = &pm_groups[pm_ngroups++];
        lstrcpyn(gr->name, val, sizeof(gr->name));
        gr->n = 0;
        gr->sel = -1;
        gr->state = 0;
        SetRectEmpty(&gr->normal);
        int v[5];
        GetPrivateProfileString(sec, "Window", "", val, sizeof(val), INI);
        if (pm_numbers(val, v, 5) >= 4 && v[2] - v[0] >= 60 && v[3] - v[1] >= 40) {
            SetRect(&gr->normal, v[0], v[1], v[2], v[3]);
            gr->state = pm_numbers(val, v, 5) == 5 ? v[4] : 0;
        }
        for (int i = 0; i < MAXITEMS; i++) {
            wsprintf(key, "Item%d", i + 1);
            if (!GetPrivateProfileString(sec, key, "", val, sizeof(val), INI))
                break;
            split_item(val, &gr->it[gr->n++]);
        }
        if (gr->n)
            gr->sel = 0;
    }
    saved_groups = pm_ngroups;
}

/* What is in the file already is not written again (WritePrivateProfileString
 * sees to that): a setup program's items come one by one, each saved, and the
 * file is written as a whole. */
BOOL pm_save(void)
{
    char sec[16], key[16], val[128];
    BOOL ok = TRUE;
    for (int g = pm_ngroups; g < saved_groups; g++) {     /* groups deleted */
        wsprintf(sec, "Group%d", g + 1);
        if (!WritePrivateProfileString(sec, NULL, NULL, INI))
            ok = FALSE;
    }
    for (int g = 0; g < pm_ngroups; g++) {
        pm_group *gr = &pm_groups[g];
        if (shell->saving)
            shell->saving(gr);
        wsprintf(sec, "Group%d", g + 1);
        if (!WritePrivateProfileString(sec, "Name", gr->name, INI))
            ok = FALSE;
        wsprintf(val, "%d %d %d %d %d", gr->normal.left, gr->normal.top,
                 gr->normal.right, gr->normal.bottom, gr->state);
        if (!WritePrivateProfileString(sec, "Window", IsRectEmpty(&gr->normal) ? NULL : val, INI))
            ok = FALSE;
        for (int i = 0; i < gr->n; i++) {
            wsprintf(key, "Item%d", i + 1);
            wsprintf(val, "%s,%s", gr->it[i].desc, gr->it[i].cmd);
            if (!WritePrivateProfileString(sec, key, val, INI))
                ok = FALSE;
        }
        for (int i = gr->n; i < MAXITEMS; i++) {          /* items deleted */
            wsprintf(key, "Item%d", i + 1);
            if (!WritePrivateProfileString(sec, key, NULL, INI))
                ok = FALSE;
        }
    }
    if (ok)
        saved_groups = pm_ngroups;
    return ok;
}

void pm_program_path(const char *cmd, char *out, int size)
{
    char prog[80];
    int n = 0, dir = 0, dot = 0;
    while (*cmd == ' ')
        cmd++;
    for (; cmd[n] && cmd[n] != ' ' && n < (int)sizeof(prog) - 5; n++) {
        prog[n] = cmd[n];
        if (cmd[n] == '\\' || cmd[n] == '/' || cmd[n] == ':')
            dir = 1, dot = 0;
        else if (cmd[n] == '.')
            dot = 1;
    }
    prog[n] = 0;
    if (!dot)
        lstrcat(prog, ".EXE");
    if (dir) {
        lstrcpyn(out, prog, size);
        return;
    }
    GetWindowsDirectory(out, (UINT)size);
    int k = lstrlen(out);
    if (k && out[k - 1] != '\\' && k < size - 1)
        lstrcat(out, "\\");
    k = lstrlen(out);
    lstrcpyn(out + k, prog, size - k);
}

HICON pm_item_icon(pm_item *it)
{
    if (!it->icon_read) {
        char path[160];
        pm_program_path(it->cmd, path, sizeof(path));
        it->icon = ExtractIconN(path);
        it->icon_read = 1;
    }
    return it->icon ? it->icon : LoadIcon(0, IDI_APPLICATION);
}

void pm_forget_icon(pm_item *it)
{
    if (it->icon)
        DestroyIcon(it->icon);
    it->icon = 0;
    it->icon_read = 0;
}

/* "DEMO.EXE" -> "Demo" */
static void title_of(const char *file, char *out, int size)
{
    const char *b = file;
    for (const char *p = file; *p; p++)
        if (*p == '\\' || *p == '/' || *p == ':')
            b = p + 1;
    int n = 0;
    for (; b[n] && b[n] != '.' && n < size - 1; n++) {
        char c = b[n];
        if (n && c >= 'A' && c <= 'Z')
            c += 32;
        else if (!n && c >= 'a' && c <= 'z')
            c -= 32;
        out[n] = c;
    }
    out[n] = 0;
}

void pm_make_main(void)
{
    char dir[128], spec[144], path[160];
    static char names[1024];
    GetWindowsDirectory(dir, sizeof(dir));
    int n = lstrlen(dir);
    if (n && dir[n - 1] != '\\')
        lstrcat(dir, "\\");
    wsprintf(spec, "%s*.EXE", dir);
    pm_group *gr = &pm_groups[0];
    lstrcpy(gr->name, "Main");
    gr->n = 0;
    gr->sel = -1;
    pm_ngroups = 1;
    WinDirListN(spec, names, sizeof(names));
    for (const char *p = names; *p && gr->n < MAXITEMS; p += lstrlen(p) + 1) {
        if (!lstrcmpi(p, "PROGMAN.EXE") || !lstrcmpi(p, "WINN.EXE") || !lstrcmpi(p, "TASKMAN.EXE") ||
            !lstrcmpi(p, "WINHELP.EXE") || !lstrcmpi(p, "PROG98.EXE"))
            continue;
        wsprintf(path, "%s%s", dir, p);
        if (!IsWinAppN(path))
            continue;
        pm_item *it = &gr->it[gr->n++];
        /* the program's own name for itself, else its file name */
        if (!GetAppInfoN(path, it->desc, sizeof(it->desc)))
            title_of(p, it->desc, sizeof(it->desc));
        lstrcpyn(it->cmd, p, sizeof(it->cmd));
        AnsiUpper(it->cmd);
    }
    if (gr->n)
        gr->sel = 0;
    pm_save();
}

int pm_group_named(const char *name)
{
    for (int g = 0; g < pm_ngroups; g++)
        if (!lstrcmpi(pm_groups[g].name, name))
            return g;
    return -1;
}

BOOL pm_items_changed(pm_group *gr)
{
    BOOL ok = pm_save();
    shell->changed(gr);
    return ok;
}

BOOL pm_remove_item(pm_group *gr, int i)
{
    pm_forget_icon(&gr->it[i]);
    for (; i < gr->n - 1; i++)
        gr->it[i] = gr->it[i + 1];
    gr->n--;
    if (gr->sel >= gr->n)
        gr->sel = gr->n - 1;
    return pm_items_changed(gr);
}

int pm_add_group(const char *name)
{
    if (pm_ngroups >= MAXGROUPS || !name[0])
        return -1;
    pm_group *gr = &pm_groups[pm_ngroups];
    memset(gr, 0, sizeof(*gr));
    lstrcpyn(gr->name, name, sizeof(gr->name));
    gr->sel = -1;
    pm_ngroups++;
    shell->open(pm_ngroups - 1);
    pm_save();
    return pm_ngroups - 1;
}

BOOL pm_delete_group(int g)
{
    pm_group *gr = &pm_groups[g];
    HWND h = gr->hwnd;
    for (int i = 0; i < gr->n; i++)
        pm_forget_icon(&gr->it[i]);
    for (; g < pm_ngroups - 1; g++)
        pm_groups[g] = pm_groups[g + 1];
    pm_ngroups--;
    g = (int)(gr - pm_groups);
    if (dde.current == g)
        dde.current = -1;
    else if (dde.current > g)
        dde.current--;
    shell->close(h);
    return pm_save();
}

/* ---------------------------------------------------------------- programs */

/* a document (its first word's extension not a program's): the program
 * WIN.INI [Extensions] names for it ("hlp=winhelp.exe ^.hlp") before it */
static void with_program(const char *cmd, char *out, int size)
{
    char ext[8], v[96];
    const char *end = cmd, *dot = NULL;
    while (*end && *end != ' ') {
        if (*end == '.')
            dot = end;
        else if (*end == '\\' || *end == ':')
            dot = NULL;
        end++;
    }
    lstrcpyn(out, cmd, size);
    if (!dot || end - dot - 1 > 3 || end - dot - 1 < 1)
        return;
    lstrcpyn(ext, dot + 1, (int)(end - dot));
    if (!lstrcmpi(ext, "EXE") || !lstrcmpi(ext, "EZ") ||
        !lstrcmpi(ext, "COM") || !lstrcmpi(ext, "BAT") ||
        !lstrcmpi(ext, "PIF") ||
        !GetProfileString("Extensions", ext, "", v, sizeof(v)) || !v[0])
        return;
    int n = 0;
    while (v[n] && v[n] != '^')
        n++;
    while (n && v[n - 1] == ' ')
        n--;
    v[n] = 0;
    if (n && n + 1 + lstrlen(cmd) < size)
        wsprintf(out, "%s %s", v, cmd);
}

BOOL pm_run(HWND owner, const char *given, int minimized)
{
    return pm_run_in(owner, given, minimized ? SW_SHOWMINNOACTIVE : SW_SHOWNORMAL, NULL);
}

BOOL pm_run_in(HWND owner, const char *given, UINT show, const char *dir)
{
    char cmd[200];
    with_program(given, cmd, sizeof(cmd));
    UINT r = WinExecInN(cmd, show, dir);
    if (r >= 32)
        return TRUE;
    char msg[300];
    wsprintf(msg, "Cannot run '%s':\n%s.", cmd,
             r == 2 ? "the file was not found" :
             r == 8 ? "there is not enough memory" :
             r == 11 ? "the executable format is invalid or unsupported" : "it cannot be started");
    MessageBox(owner, msg, shell->title, MB_OK | MB_ICONEXCLAMATION);
    return FALSE;
}

/* The startup list is a snapshot: WinExec can yield, and a running program
 * can modify groups through DDE while the remaining items are starting. */
void pm_run_startup(void (*run)(const char *cmd))
{
    static int started;
    static char commands[MAXITEMS][sizeof(pm_groups[0].it[0].cmd)];
    if (started)
        return;
    started = 1;
    for (int g = 0; g < pm_ngroups; g++) {
        pm_group *gr = &pm_groups[g];
        if (lstrcmpi(gr->name, "Startup"))
            continue;
        int n = 0;
        for (int i = 0; i < gr->n && n < MAXITEMS; i++) {
            if (gr->it[i].cmd[0])
                lstrcpyn(commands[n++], gr->it[i].cmd, sizeof(commands[0]));
        }
        for (int i = 0; i < n; i++)
            run(commands[i]);
        break;
    }
}

/* ---------------------------------------------------------------- dialogs */

static const DLGTEMPLATE_N item_tpl = {
    WS_POPUP | WS_CAPTION | WS_SYSMENU | DS_MODALFRAME, 6, 30, 40, 220, 64,
    NULL, NULL, "Program Item Properties", 0, NULL
};
static const DLGITEM_N item_items[] = {
    { 6, 8, 54, 10, -1, SS_LEFT | WS_VISIBLE, "STATIC", "&Description:" },
    { 62, 6, 100, 12, IDC_DESC, ES_LEFT | ES_AUTOHSCROLL | WS_BORDER | WS_TABSTOP | WS_VISIBLE, "EDIT", "" },
    { 6, 26, 54, 10, -1, SS_LEFT | WS_VISIBLE, "STATIC", "&Command Line:" },
    { 62, 24, 100, 12, IDC_CMD, ES_LEFT | ES_AUTOHSCROLL | WS_BORDER | WS_TABSTOP | WS_VISIBLE, "EDIT", "" },
    { 170, 6, 44, 14, IDOK, BS_DEFPUSHBUTTON | WS_TABSTOP | WS_VISIBLE, "BUTTON", "OK" },
    { 170, 24, 44, 14, IDCANCEL, BS_PUSHBUTTON | WS_TABSTOP | WS_VISIBLE, "BUTTON", "Cancel" },
};

static const DLGTEMPLATE_N group_tpl = {
    WS_POPUP | WS_CAPTION | WS_SYSMENU | DS_MODALFRAME, 4, 30, 40, 220, 46,
    NULL, NULL, "Program Group Properties", 0, NULL
};
static const DLGITEM_N group_items[] = {
    { 6, 8, 54, 10, -1, SS_LEFT | WS_VISIBLE, "STATIC", "&Description:" },
    { 62, 6, 100, 12, IDC_DESC, ES_LEFT | ES_AUTOHSCROLL | WS_BORDER | WS_TABSTOP | WS_VISIBLE, "EDIT", "" },
    { 170, 6, 44, 14, IDOK, BS_DEFPUSHBUTTON | WS_TABSTOP | WS_VISIBLE, "BUTTON", "OK" },
    { 170, 24, 44, 14, IDCANCEL, BS_PUSHBUTTON | WS_TABSTOP | WS_VISIBLE, "BUTTON", "Cancel" },
};

static const DLGTEMPLATE_N run_tpl = {
    WS_POPUP | WS_CAPTION | WS_SYSMENU | DS_MODALFRAME, 5, 30, 40, 220, 56,
    NULL, NULL, "Run", 0, NULL
};
static const DLGITEM_N run_items[] = {
    { 6, 6, 120, 10, -1, SS_LEFT | WS_VISIBLE, "STATIC", "&Command Line:" },
    { 6, 18, 156, 12, IDC_CMD, ES_LEFT | ES_AUTOHSCROLL | WS_BORDER | WS_TABSTOP | WS_VISIBLE, "EDIT", "" },
    { 6, 36, 120, 10, IDC_MIN, BS_AUTOCHECKBOX | WS_TABSTOP | WS_VISIBLE, "BUTTON", "Run &Minimized" },
    { 170, 6, 44, 14, IDOK, BS_DEFPUSHBUTTON | WS_TABSTOP | WS_VISIBLE, "BUTTON", "OK" },
    { 170, 24, 44, 14, IDCANCEL, BS_PUSHBUTTON | WS_TABSTOP | WS_VISIBLE, "BUTTON", "Cancel" },
};

static pm_item  edit_item;           /* dialog <-> caller */
static int      run_min;

static BOOL CALLBACK ItemProc(HWND dlg, UINT msg, WPARAM wp, LPARAM lp)
{
    (void)lp;
    switch (msg) {
    case WM_INITDIALOG:
        SetDlgItemText(dlg, IDC_DESC, edit_item.desc);
        SendDlgItemMessage(dlg, IDC_DESC, EM_LIMITTEXT, sizeof(edit_item.desc) - 1, 0);
        if (GetDlgItem(dlg, IDC_CMD)) {
            SetDlgItemText(dlg, IDC_CMD, edit_item.cmd);
            SendDlgItemMessage(dlg, IDC_CMD, EM_LIMITTEXT, sizeof(edit_item.cmd) - 1, 0);
        }
        return TRUE;
    case WM_COMMAND:
        if (wp == IDOK) {
            GetDlgItemText(dlg, IDC_DESC, edit_item.desc, sizeof(edit_item.desc));
            if (GetDlgItem(dlg, IDC_CMD)) {
                GetDlgItemText(dlg, IDC_CMD, edit_item.cmd, sizeof(edit_item.cmd));
                if (!edit_item.cmd[0]) {
                    MessageBox(dlg, "Please type a command line.", shell->title,
                               MB_OK | MB_ICONEXCLAMATION);
                    SetFocus(GetDlgItem(dlg, IDC_CMD));
                    return TRUE;
                }
                if (!edit_item.desc[0]) {
                    char path[160];
                    pm_program_path(edit_item.cmd, path, sizeof(path));
                    if (!GetAppInfoN(path, edit_item.desc, sizeof(edit_item.desc)))
                        title_of(edit_item.cmd, edit_item.desc, sizeof(edit_item.desc));
                }
            } else if (!edit_item.desc[0]) {
                MessageBox(dlg, "Please type a description.", shell->title,
                           MB_OK | MB_ICONEXCLAMATION);
                SetFocus(GetDlgItem(dlg, IDC_DESC));
                return TRUE;
            }
            EndDialog(dlg, IDOK);
            return TRUE;
        }
        if (wp == IDCANCEL) {
            EndDialog(dlg, IDCANCEL);
            return TRUE;
        }
        break;
    }
    return FALSE;
}

static BOOL CALLBACK RunProc(HWND dlg, UINT msg, WPARAM wp, LPARAM lp)
{
    (void)lp;
    switch (msg) {
    case WM_INITDIALOG:
        SetDlgItemText(dlg, IDC_CMD, edit_item.cmd);
        CheckDlgButton(dlg, IDC_MIN, run_min);
        return TRUE;
    case WM_COMMAND:
        if (wp == IDOK) {
            GetDlgItemText(dlg, IDC_CMD, edit_item.cmd, sizeof(edit_item.cmd));
            run_min = IsDlgButtonChecked(dlg, IDC_MIN);
            EndDialog(dlg, edit_item.cmd[0] ? IDOK : IDCANCEL);
            return TRUE;
        }
        if (wp == IDCANCEL) {
            EndDialog(dlg, IDCANCEL);
            return TRUE;
        }
        break;
    }
    return FALSE;
}

BOOL pm_edit_item(HWND owner, pm_item *it)
{
    edit_item = *it;
    if (DialogBoxIndirectN(hinst, &item_tpl, item_items, owner, ItemProc) != IDOK)
        return FALSE;
    if (lstrcmpi(edit_item.cmd, it->cmd)) {
        pm_forget_icon(it);             /* another program: its icon */
        edit_item.icon = 0;
        edit_item.icon_read = 0;
    }
    *it = edit_item;
    return TRUE;
}

BOOL pm_edit_group(HWND owner, char *name, int size)
{
    lstrcpyn(edit_item.desc, name, sizeof(edit_item.desc));
    if (DialogBoxIndirectN(hinst, &group_tpl, group_items, owner, ItemProc) != IDOK)
        return FALSE;
    lstrcpyn(name, edit_item.desc, size);
    return TRUE;
}

BOOL pm_ask_run(HWND owner, char *cmd, int size, int *minimized)
{
    static int run_minimized;
    lstrcpyn(edit_item.cmd, cmd, sizeof(edit_item.cmd));
    run_min = run_minimized;
    if (DialogBoxIndirectN(hinst, &run_tpl, run_items, owner, RunProc) != IDOK)
        return FALSE;
    *minimized = run_minimized = run_min;
    lstrcpyn(cmd, edit_item.cmd, size);
    return TRUE;
}

/* ---------------------------------------------------------------- DDE */

static int atoi_(const char *s)
{
    int v = 0, neg = *s == '-';
    for (s += neg; *s >= '0' && *s <= '9'; s++)
        v = v * 10 + (*s - '0');
    return neg ? -v : v;
}

/* Windows 3.x GROUPHEADER / ITEMDATA (SDK Programmer's Reference, vol. 4,
 * chapter 5).  Import the commands and captions from an existing .GRP;
 * WINN keeps its own groups in PROGMAN.INI and extracts icons from EXEs. */
static unsigned grp_word(const BYTE *p, unsigned off)
{
    return (unsigned)p[off] | (unsigned)p[off + 1] << 8;
}

static const char *grp_string(const BYTE *p, unsigned size, unsigned off)
{
    if (!off || off >= size)
        return NULL;
    for (unsigned i = off; i < size; i++)
        if (!p[i])
            return (const char *)(p + off);
    return NULL;
}

static int grp_import(pm_group *gr, const char *path)
{
    HFILE f = _lopen(path, OF_READ);
    if (f == HFILE_ERROR)
        return 0;                       /* CreateGroup may name a new file */
    LONG size = _llseek(f, 0, 2);
    if (size < 34 || size > 65534L) {
        _lclose(f);
        return 0;
    }
    HGLOBAL h = GlobalAlloc(GMEM_MOVEABLE, (DWORD)size);
    BYTE *p = h ? (BYTE *)GlobalLock(h) : NULL;
    int good = p && _llseek(f, 0, 0) == 0 && _hread(f, p, size) == size;
    _lclose(f);
    if (good) {
        unsigned cb = grp_word(p, 6), count = grp_word(p, 32);
        good = !memcmp(p, "PMCC", 4) && cb >= 34 && cb <= (unsigned)size &&
               count <= (cb - 34) / 2;
        if (good) {
            for (unsigned i = 0; i < count && gr->n < MAXITEMS; i++) {
                unsigned at = grp_word(p, 34 + i * 2);
                if (!at || at > cb || cb - at < 24)
                    continue;           /* empty or malformed item */
                const char *name = grp_string(p, cb, grp_word(p, at + 18));
                const char *cmd = grp_string(p, cb, grp_word(p, at + 20));
                if (!cmd || !cmd[0])
                    continue;
                pm_item *it = &gr->it[gr->n++];
                lstrcpyn(it->cmd, cmd, sizeof(it->cmd));
                if (name && name[0])
                    lstrcpyn(it->desc, name, sizeof(it->desc));
                else
                    title_of(cmd, it->desc, sizeof(it->desc));
            }
            if (gr->n)
                gr->sel = 0;
        }
    }
    if (p)
        GlobalUnlock(h);
    if (h)
        GlobalFree(h);
    return good;
}

/* a group of the name (made when there is none): its index, -1 if none
 * can be made. CreateGroup(name,path) can refer to an existing .GRP. */
static int dde_group(const char *name, const char *path)
{
    int g = pm_group_named(name);
    if (g >= 0) {
        pm_group *gr = &pm_groups[g];
        /* A group can have been saved even if its MDI window was not made. */
        if (!gr->hwnd && !shell->open(g))
            return -1;
        /* A previously created empty group may now have a .GRP to import. */
        if (!gr->n && path && path[0] && grp_import(gr, path)) {
            if (!pm_items_changed(gr))
                return -1;
        } else if (!pm_save()) {
            return -1;               /* retry a previously failed write */
        }
        return g;
    }
    if (pm_ngroups >= MAXGROUPS || !name[0])
        return -1;
    pm_group *gr = &pm_groups[pm_ngroups];
    memset(gr, 0, sizeof(*gr));
    lstrcpyn(gr->name, name, sizeof(gr->name));
    gr->sel = -1;
    if (path && path[0])
        grp_import(gr, path);
    pm_ngroups++;
    if (!shell->open(pm_ngroups - 1)) {
        pm_ngroups--;                   /* do not persist an invisible group */
        memset(gr, 0, sizeof(*gr));
        return -1;
    }
    if (!pm_save())
        return -1;                   /* leave it in memory so a retry can save it */
    return pm_ngroups - 1;
}

static int item_named(pm_group *gr, const char *name)
{
    for (int i = 0; i < gr->n; i++)
        if (!lstrcmpi(gr->it[i].desc, name))
            return i;
    return -1;
}

/* "[Cmd(a,"b, c",d)][Cmd2]...": each command and its arguments (quotes
 * kept out); 1 when all were done */
static int dde_execute(const char *s)
{
    int ok = 1, commands = 0;
    while (*s) {
        while (*s && *s != '[')
            s++;
        if (!*s)
            break;
        s++;
        char name[24], arg[8][96];
        int n = 0, k = 0;
        while (*s == ' ')
            s++;
        while (*s && *s != '(' && *s != ']' && *s != ' ' && k < (int)sizeof(name) - 1)
            name[k++] = *s++;
        name[k] = 0;
        while (*s == ' ')
            s++;
        if (*s == '(') {
            s++;
            for (;;) {
                int q = 0;
                k = 0;
                while (*s == ' ')
                    s++;
                while (*s && (q || (*s != ',' && *s != ')'))) {
                    if (*s == '"')
                        q = !q;
                    else if (n < 8 && k < (int)sizeof(arg[0]) - 1)
                        arg[n][k++] = *s;
                    s++;
                }
                while (k && arg[n < 8 ? n : 7][k - 1] == ' ')
                    k--;
                if (n < 8)
                    arg[n++][k] = 0;
                if (*s != ',')
                    break;
                s++;
            }
            if (*s == ')')
                s++;
        }
        while (*s && *s != ']')
            s++;
        if (!*s)
            return 0;               /* never acknowledge a truncated command */
        s++;
        commands++;
        for (int i = n; i < 8; i++)
            arg[i][0] = 0;
        if (!lstrcmpi(name, "CreateGroup") || !lstrcmpi(name, "ShowGroup")) {
            int create = !lstrcmpi(name, "CreateGroup");
            int g = create ? dde_group(arg[0], arg[1]) : pm_group_named(arg[0]);
            if (g >= 0 && !pm_groups[g].hwnd && !shell->open(g))
                g = -1;
            if (g < 0) {
                ok = 0;
                continue;
            }
            dde.current = g;
            shell->show(g, create ? SW_SHOWNORMAL :
                       n > 1 ? atoi_(arg[1]) : SW_SHOWNORMAL);
        } else if (!lstrcmpi(name, "AddItem")) {
            pm_group *gr = dde.current >= 0 && dde.current < pm_ngroups ? &pm_groups[dde.current] : NULL;
            if (!gr || !arg[0][0] || gr->n >= MAXITEMS) {
                ok = 0;
                continue;
            }
            pm_item *it = &gr->it[gr->n];
            memset(it, 0, sizeof(*it));
            lstrcpyn(it->cmd, arg[0], sizeof(it->cmd));
            if (arg[1][0])
                lstrcpyn(it->desc, arg[1], sizeof(it->desc));
            else
                title_of(arg[0], it->desc, sizeof(it->desc));
            gr->n++;
            if (!pm_items_changed(gr))
                ok = 0;             /* a failed INI write is not a DDE success */
        } else if (!lstrcmpi(name, "DeleteItem") || !lstrcmpi(name, "ReplaceItem")) {
            pm_group *gr = dde.current >= 0 && dde.current < pm_ngroups ? &pm_groups[dde.current] : NULL;
            int i = gr ? item_named(gr, arg[0]) : -1;
            if (i < 0 || !pm_remove_item(gr, i))
                ok = 0;
        } else if (!lstrcmpi(name, "DeleteGroup")) {
            int g = pm_group_named(arg[0]);
            if (g < 0) {
                ok = 0;
                continue;
            }
            if (!pm_delete_group(g))
                ok = 0;
        } else if (!lstrcmpi(name, "Reload") || !lstrcmpi(name, "ExitProgman")) {
            /* the groups are what PROGMAN.INI has; the shell stays */
        } else {
            ok = 0;
        }
    }
    return ok && commands != 0;
}

static HDDEDATA CALLBACK dde_callback(UINT type, UINT fmt, HCONV conv, HSZ hsz1, HSZ hsz2,
                                      HDDEDATA data, DWORD d1, DWORD d2)
{
    (void)conv; (void)d1; (void)d2;
    switch (type) {
    case XTYP_CONNECT:
        return hsz1 == dde.name && hsz2 == dde.name;
    case XTYP_EXECUTE: {
        DWORD size = dde.get_data(data, NULL, 0, 0);
        HGLOBAL h = size && size <= 65536u ? GlobalAlloc(GMEM_MOVEABLE, size) : 0;
        char *text = h ? (char *)GlobalLock(h) : NULL;
        int ok = 0;
        if (text) {
            DWORD n = dde.get_data(data, (LPBYTE)text, size, 0);
            if (n == size && memchr(text, 0, size))
                ok = dde_execute(text);
            GlobalUnlock(h);
        }
        if (h)
            GlobalFree(h);
        return ok ? DDE_FACK : DDE_FNOTPROCESSED;
    }
    case XTYP_REQUEST: {
        if (hsz2 != dde.groups || fmt != CF_TEXT)
            return 0;
        static char list[MAXGROUPS * 34 + 1];
        int k = 0;
        for (int g = 0; g < pm_ngroups; g++)
            k += wsprintf(list + k, "%s\r\n", pm_groups[g].name);
        list[k] = 0;
        return dde.create_data(dde.inst, (LPBYTE)list, (DWORD)k + 1, 0, dde.groups, CF_TEXT, 0);
    }
    }
    return 0;
}

/* DDEML's function of the name (void (*)(void): any function's type) */
static void (*dde_proc(const char *name))(void)
{
    return (void (*)(void))GetProcAddress(dde.lib, name);
}

/* DDE's messages, to the frame: the same as DDEML's */
static int is_progman(ATOM a)
{
    char s[16];
    return !a || (GlobalGetAtomName(a, s, sizeof(s)) && !lstrcmpi(s, "PROGMAN"));
}

LRESULT pm_dde_message(HWND h, UINT msg, WPARAM wp, LPARAM lp)
{
    HWND client = (HWND)wp;
    switch (msg) {
    case WM_DDE_INITIATE:
        if (is_progman(LOWORD(lp)) && is_progman(HIWORD(lp)) && client != h)
            SendMessage(client, WM_DDE_ACK, (WPARAM)h,
                        MAKELPARAM(GlobalAddAtom("PROGMAN"), GlobalAddAtom("PROGMAN")));
        return 0;
    case WM_DDE_EXECUTE: {
        HGLOBAL cmds = (HGLOBAL)HIWORD(lp);
        DWORD size = cmds ? GlobalSize(cmds) : 0;
        const char *s = size && size <= 65536u ? (const char *)GlobalLock(cmds) : NULL;
        int ok = 0;
        if (s) {
            DWORD len = 0;
            while (len < size && s[len])
                len++;
            if (len < size)         /* only execute a complete, NUL-ended command */
                ok = dde_execute(s);
            GlobalUnlock(cmds);
        }
        PostMessage(client, WM_DDE_ACK, (WPARAM)h, MAKELPARAM(ok ? 0x8000 : 0, cmds));
        return 0;
    }
    case WM_DDE_REQUEST: {
        char item[16];
        ATOM a = HIWORD(lp);
        if (LOWORD(lp) == CF_TEXT && GlobalGetAtomName(a, item, sizeof(item)) &&
            !lstrcmpi(item, "Groups")) {
            HGLOBAL d = GlobalAlloc(GMEM_MOVEABLE | GMEM_DDESHARE, 4 + MAXGROUPS * 34 + 1);
            char *p = d ? (char *)GlobalLock(d) : NULL;
            if (p) {
                p[0] = 0;
                p[1] = 0x30;            /* fResponse, fRelease: the client frees it */
                p[2] = CF_TEXT;
                p[3] = 0;
                int k = 4;
                for (int g = 0; g < pm_ngroups; g++)
                    k += wsprintf(p + k, "%s\r\n", pm_groups[g].name);
                p[k] = 0;
                GlobalUnlock(d);
                if (PostMessage(client, WM_DDE_DATA, (WPARAM)h, MAKELPARAM(d, a)))
                    return 0;
                GlobalFree(d);
            }
        }
        PostMessage(client, WM_DDE_ACK, (WPARAM)h, MAKELPARAM(0, a));
        return 0;
    }
    case WM_DDE_TERMINATE:
        PostMessage(client, WM_DDE_TERMINATE, (WPARAM)h, 0);
        return 0;
    case WM_DDE_ADVISE: case WM_DDE_UNADVISE: case WM_DDE_POKE:
        PostMessage(client, WM_DDE_ACK, (WPARAM)h, MAKELPARAM(0, HIWORD(lp)));
        return 0;
    }
    return 0;
}

void pm_dde_start(void)
{
    dde.lib = LoadLibrary("DDEML");
    if (dde.lib < 32)
        return;
    DDEINITIALIZE init = (DDEINITIALIZE)dde_proc("DdeInitialize");
    DDECREATESTRINGHANDLE str = (DDECREATESTRINGHANDLE)dde_proc("DdeCreateStringHandle");
    DDENAMESERVICE name = (DDENAMESERVICE)dde_proc("DdeNameService");
    dde.get_data = (DDEGETDATA)dde_proc("DdeGetData");
    dde.create_data = (DDECREATEDATAHANDLE)dde_proc("DdeCreateDataHandle");
    if (!init || !str || !name || !dde.get_data || !dde.create_data ||
        init(&dde.inst, dde_callback, CBF_FAIL_POKES | CBF_FAIL_ADVISES |
             CBF_SKIP_REGISTRATIONS | CBF_SKIP_UNREGISTRATIONS, 0)) {
        FreeLibrary(dde.lib);
        dde.lib = 0;
        dde.inst = 0;
        return;
    }
    dde.name = str(dde.inst, "PROGMAN", CP_WINANSI);
    dde.groups = str(dde.inst, "Groups", CP_WINANSI);
    name(dde.inst, dde.name, 0, DNS_REGISTER);
}

void pm_dde_stop(void)
{
    if (!dde.lib)
        return;
    DDEUNINITIALIZE uninit = (DDEUNINITIALIZE)dde_proc("DdeUninitialize");
    if (uninit)
        uninit(dde.inst);
    FreeLibrary(dde.lib);
    dde.lib = 0;
}
