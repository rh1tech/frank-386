/*
 * prog98.h - PROG98.EXE's parts: the desktop and the start (prog98.c), the
 * taskbar (p98bar.c), the Start menu and Shut Down (p98menu.c), the folder
 * windows (p98fold.c). The program groups are the Program Manager's
 * (../progman/pmgroup.c).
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
       ICO_VOLUME };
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
} p98_state;
extern p98_state p98;

/* prog98.c */
void p98_save_settings(void);
void p98_run(HWND owner, const char *cmd);              /* a program, a document, a folder */
void p98_control(HWND owner, const char *applet);       /* the Control Panel's ("": all of it) */
BOOL p98_desk_add(const char *desc, const char *cmd);   /* a shortcut on the desktop */
void p98_end(void);                                     /* closed, the other shell stays */
/* an icon with its name under it: the picture 32 x 32 at the top of the
 * cell; back: the names' background (a colour), or (COLORREF)-1 */
#define CELL_W 80
int  p98_cell_h(void);
void p98_draw_cell(HDC dc, const RECT *cell, HICON icon, const char *name, int selected,
                   int focus, COLORREF ink, COLORREF back);
/* the place of a program's icon in the middle of the screen, for dialogs */
void p98_center(HWND dlg);

/* p98bar.c */
BOOL p98_bar_create(void);
void p98_bar_settings(void);                            /* they changed */
void p98_bar_properties(HWND owner);
void p98_back_to(HWND was, HWND owner);
void p98_minimize_all(void);

/* p98menu.c */
int  p98_start_menu(int x, int y);                      /* what is chosen, 0 nothing */
void p98_start_command(int id);
void p98_init_popup(HMENU menu);                        /* the bar's WM_INITMENUPOPUP */
void p98_shut_down(HWND owner);
void p98_run_dialog(HWND owner);
void p98_doc_opened(const char *path);                  /* into Documents */

/* p98fold.c */
enum { FOLD_COMPUTER, FOLD_DIR, FOLD_PROGRAMS, FOLD_GROUP };
BOOL p98_folder_init(void);
void p98_open_folder(int kind, const char *path);       /* a group's: its name */
void p98_groups_changed(void);
const char *p98_name_of(const char *path);              /* after the last '\' */
BOOL p98_is_program(const char *file);
BOOL p98_ask_name(HWND owner, const char *title, const char *prompt, char *name, int size);

#endif /* MURM_PROG98_H */
