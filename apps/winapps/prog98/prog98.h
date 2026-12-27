/*
 * prog98.h - PROG98.EXE's parts: the desktop and the start (prog98.c), the
 * taskbar (p98bar.c), the Start menu and Shut Down (p98menu.c), the folder
 * windows (p98fold.c), the work with files and the Recycle Bin (p98file.c),
 * the shortcuts' files (p98link.c). The program groups are the Program
 * Manager's (../progman/pmgroup.c).
 *
 * Copyright (c) 2026 murm386 contributors. MIT License.
 */
#ifndef MURM_PROG98_H
#define MURM_PROG98_H

#include "../progman/pmgroup.h"

#define P98_INI     "PROG98.INI"
#define P98_TITLE   "PROG98"

/* the icons of the program, in the order of CMakeLists.txt */
enum { ICO_PROG98 = 1, ICO_COMPUTER, ICO_FOLDER, ICO_DOCUMENT, ICO_PROGRAM, ICO_DRIVE, ICO_FLOPPY,
       ICO_PROGRAMS, ICO_DOCS, ICO_SETTINGS, ICO_HELP, ICO_RUN, ICO_SHUTDOWN, ICO_TASKBAR, ICO_START,
       ICO_VOLUME, ICO_BIN, ICO_BIN_FULL, ICO_ARROW, ICO_CDROM };
#define p98_own_icon(n) LoadIcon(p98.inst, MAKEINTRESOURCE(n))

/* another PROG98 started: the folder (lParam, a string; "" My Computer)
 * to be opened, to the taskbar */
#define WM_P98_OPEN     (WM_USER + 10)
#define WM_P98_TRAY     (WM_USER + 11)  /* the volume icon's */
#define WM_P98_STARTUP  (WM_USER + 12)

#ifndef min
#define min(a, b) ((a) < (b) ? (a) : (b))
#define max(a, b) ((a) > (b) ? (a) : (b))
#endif

typedef struct {
    HINSTANCE inst;
    HWND desk, bar;
    int  addon;                 /* another shell runs, this is a taskbar for it */
    int  line_h, char_w;        /* the icons' names' font's */
    /* PROG98.INI [Settings] */
    int  look, on_top, auto_hide, clock, volume, small_icons;
    int  edge, rows, width;     /* the taskbar's: ABE_BOTTOM..., rows of buttons, pixels at the sides */
    int  bin_percent;           /* the Recycle Bin's part of a disk, 0: files are deleted at once */
} p98_state;
extern p98_state p98;

#define P98_PATH    96              /* a full path's, its NUL too */

/* what is dragged: files (their full paths, each with its NUL, one more at
 * the end), or an icon of a group or of the desktop */
typedef struct {
    const char *files;
    const pm_item *item;
    void (*remove)(void);           /* the icon, dropped on the Recycle Bin */
    int   right;                    /* with the right button: a menu asks what to do */
    int   group;                    /* the icon goes to another group, not its copy */
} p98_drag;

/* what is under the mouse */
enum { DROP_NONE, DROP_DIR, DROP_RUN, DROP_WINDOW, DROP_BIN, DROP_DESK, DROP_GROUP, DROP_HERE };
typedef struct {
    int   kind;
    HWND  h;
    int   item;                     /* the window's, -1: its background */
    int   x, y;                     /* of the screen */
    char  path[P98_PATH + 4];       /* the directory with its '\\', the program, the group */
} p98_drop;

/* prog98.c */
void p98_save_settings(void);
void p98_run(HWND owner, const char *cmd);              /* a program, a document, a folder */
void p98_control(HWND owner, const char *applet);       /* the Control Panel's ("": all of it) */
BOOL p98_desk_add(const char *desc, const char *cmd);   /* a shortcut on the desktop */
BOOL p98_desk_add_at(const char *desc, const char *cmd, int x, int y);
void p98_desk_target(p98_drop *t);
void p98_desk_mark(int item);                           /* what is dragged would go to it (-1 none) */
void p98_desk_changed(void);                            /* the Recycle Bin is empty now, or is not */
void p98_end(void);                                     /* closed, the other shell stays */
/* an icon with its name under it: the picture 32 x 32 at the top of the
 * cell, with a shortcut's arrow (link); back: the names' background (a
 * colour), or (COLORREF)-1 */
#define CELL_W 80
int  p98_cell_h(void);
void p98_draw_cell(HDC dc, const RECT *cell, HICON icon, int link, const char *name, int selected,
                   int focus, COLORREF ink, COLORREF back);
/* the room the taskbar leaves is another one: the desktop's icons go with it */
void p98_work_changed(void);
/* a dialog in the middle of that room */
void p98_center(HWND dlg);

/* p98bar.c */
BOOL p98_bar_create(void);
void p98_bar_settings(void);                            /* they changed */
void p98_bar_properties(HWND owner);
void p98_back_to(HWND was, HWND owner);
void p98_minimize_all(void);
void p98_bar_dragged(int x, int y);                     /* files over it, the mouse at x, y of the screen */

/* p98menu.c */
int  p98_start_menu(int x, int y, UINT align);          /* TPM_...; what is chosen, 0 nothing */
void p98_start_command(int id);
void p98_init_popup(HMENU menu);                        /* the bar's WM_INITMENUPOPUP */
void p98_shut_down(HWND owner);
void p98_run_dialog(HWND owner);
void p98_doc_opened(const char *path);                  /* into Documents */

/* p98fold.c */
enum { FOLD_COMPUTER, FOLD_DIR, FOLD_PROGRAMS, FOLD_GROUP, FOLD_BIN };
BOOL p98_folder_init(void);
void p98_open_folder(int kind, const char *path);       /* a group's: its name */
void p98_groups_changed(void);
void p98_files_changed(const char *dir);                /* with its '\\'; NULL: the Recycle Bin */
BOOL p98_fold_target(p98_drop *t);                      /* FALSE: not a folder window */
void p98_fold_mark(HWND h, int item);
const char *p98_name_of(const char *path);              /* after the last '\' */
BOOL p98_is_program(const char *file);
BOOL p98_ask_name(HWND owner, const char *title, const char *prompt, char *name, int size);

/* p98file.c; dir with its '\\' */
void *p98_alloc(DWORD n);                               /* zeroed */
void p98_free(void *p);
const char *p98_next(const char *file);                 /* the list's next one */
BOOL p98_is_directory(const char *name);
void p98_free_name(const char *dir, const char *name, char *out);   /* NAME-2.TXT, if NAME.TXT is there */
BOOL p98_busy(void);                                    /* files are being copied, moved or deleted */
void p98_transfer(HWND owner, const char *files, const char *dir, int move);
BOOL p98_delete(HWND owner, const char *files, int for_good, int ask);
BOOL p98_add_files(HWND owner, char *line, const char *files);      /* to a command line of 128 */
void p98_link_files(HWND owner, const char *files, const char *dir, int x, int y);  /* dir NULL: the desktop */
void p98_clip_set(char *files, int cut);                /* p98_alloc'ed; Cut or Copy */
BOOL p98_clip_there(void);
void p98_paste(HWND owner, const char *dir);
void p98_paste_links(HWND owner, const char *dir, int x, int y);
void p98_drag_over(const p98_drag *d);
int  p98_drag_drop(HWND owner, const p98_drag *d);      /* DROP_: where it was */
void p98_drag_end(void);                                /* none of it */

#define P98_MAXBIN  512
typedef struct {
    char  path[P98_PATH];           /* where it was */
    char  real[24];                 /* the file in the bin */
    DWORD size;
    WORD  date, time;               /* it was deleted */
    BYTE  attr;
} p98_bin_item;
int  p98_bin_list(p98_bin_item *out, int max);
BOOL p98_bin_full(int look);                            /* look: not as it was known */
void p98_restore(HWND owner, const char *files);
void p98_empty_bin(HWND owner);
void p98_bin_properties(HWND owner);

/* p98link.c: shortcuts' files (.LNK) */
typedef struct {
    char  target[P98_PATH + 2], args[80], dir[P98_PATH], icon[P98_PATH], desc[64];
    int   icon_index;
    WORD  show, hotkey;             /* SW_ */
} p98_link;
BOOL p98_is_link(const char *file);
BOOL p98_link_read(const char *path, p98_link *l);
BOOL p98_link_write(const char *path, const p98_link *l);
BOOL p98_link_make(HWND owner, const char *dir, const char *name, const char *cmd);
BOOL p98_link_command(const char *path, char *cmd, int size);       /* its program with its arguments */
void p98_link_run(HWND owner, const char *path, const char *files);
void p98_link_properties(HWND owner, const char *path);
/* its target's icon, one to be destroyed; else 0 and the program's own (ICO_) */
HICON p98_link_icon(const char *path, int *own);

#endif /* MURM_PROG98_H */
