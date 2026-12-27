/*
 * pmgroup.h - the program groups of PROGMAN.INI, for the shells that have
 * them: the Program Manager (progman.c) and PROG98 (its Start menu and
 * folders). pmgroup.c keeps them, asks for an item's or a group's
 * properties, runs what an item names and is the DDE server PROGMAN; a
 * shell shows them.
 *
 * Copyright (c) 2026 murm386 contributors. MIT License.
 */
#ifndef MURM_PMGROUP_H
#define MURM_PMGROUP_H

#include "windows.h"

#define INI         "PROGMAN.INI"
#define MAXGROUPS   8
#define MAXITEMS    24

typedef struct {
    char  desc[32];
    char  cmd[80];
    HICON icon;                     /* from the program file, read when first drawn */
    int   icon_read;
} pm_item;

typedef struct {
    char    name[32];
    int     n;
    pm_item it[MAXITEMS];
    HWND    hwnd;                   /* the Program Manager's window of it */
    int     sel;                    /* selected item, -1 none */
    int     scroll, doc_h, cols;
    RECT    normal;                 /* restored position, client coordinates */
    int     state;                  /* 0 normal, 1 maximized, 2 minimized */
} pm_group;

/* what a shell does as the groups change (DDE's commands, the dialogs) */
typedef struct {
    const char *title;              /* its message boxes' */
    int  (*open)(int g);            /* group g has its window (made); 0: it cannot */
    void (*close)(HWND h);          /* the window of a group that is no more (0: none) */
    void (*show)(int g, int cmd);   /* CreateGroup, ShowGroup: SW_ */
    void (*changed)(pm_group *gr);  /* its items */
    void (*saving)(pm_group *gr);   /* about to be saved: its window's state (NULL: as it is) */
} pm_shell;

extern pm_group pm_groups[MAXGROUPS];
extern int pm_ngroups;

/* the shell, before anything else here */
void  pm_init(const pm_shell *shell, HINSTANCE inst);
void  pm_load(void);
BOOL  pm_save(void);
/* first start: a Main group with the Windows applications next to WINN.EXE */
void  pm_make_main(void);
int   pm_group_named(const char *name);         /* its index, -1 none */
/* a new group, its window opened: its index, -1 */
int   pm_add_group(const char *name);
BOOL  pm_delete_group(int g);
BOOL  pm_items_changed(pm_group *gr);           /* saved, the shell told */
BOOL  pm_remove_item(pm_group *gr, int i);

HICON pm_item_icon(pm_item *it);
void  pm_forget_icon(pm_item *it);
/* the program file of a command line: "NOTEPAD X.TXT" -> "C:\\WINN\\NOTEPAD.EXE" */
void  pm_program_path(const char *cmd, char *out, int size);
/* "a b c d [e]" -> numbers; returns how many */
int   pm_numbers(const char *s, int *v, int max);

/* the dialogs: TRUE with OK */
BOOL  pm_edit_item(HWND owner, pm_item *it);
BOOL  pm_edit_group(HWND owner, char *name, int size);
BOOL  pm_ask_run(HWND owner, char *cmd, int size, int *minimized);

/* a command line, a document's with its program; a message if it cannot be run */
BOOL  pm_run(HWND owner, const char *cmd, int minimized);
/* the same with its SW_, started in dir (NULL or "": its own directory) */
BOOL  pm_run_in(HWND owner, const char *cmd, UINT show, const char *dir);
/* the items of the group Startup, once */
void  pm_run_startup(void (*run)(const char *cmd));

/* the DDE server PROGMAN: DDEML's, and the messages the shell's window of
 * the class Progman gets (pm_dde_is: those it hands to pm_dde_message) */
void  pm_dde_start(void);
void  pm_dde_stop(void);
#define pm_dde_is(msg) ((msg) >= WM_DDE_FIRST && (msg) <= WM_DDE_LAST && \
                        (msg) != WM_DDE_ACK && (msg) != WM_DDE_DATA)
LRESULT pm_dde_message(HWND h, UINT msg, WPARAM wp, LPARAM lp);

#endif /* MURM_PMGROUP_H */
