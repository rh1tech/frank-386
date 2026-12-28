/*
 * ne_guest_int.h - what the Win16 services of ne_guest_user.c and
 * ne_guest_call.c share: the state of a running program, its arguments.
 *
 * Copyright (c) 2026 murm386 contributors. MIT License.
 */
#ifndef WINN_NE_GUEST_INT_H
#define WINN_NE_GUEST_INT_H

#include <string.h>
#include "wincore.h"
#include "ne_guest_api.h"

/* the display driver's module (GetModuleHandle("DISPLAY")): Windows 2.x's
 * programs load the system's bitmaps, cursors and icons from it (Word for
 * Windows 1.0), as LoadBitmap(NULL, ...) does now */
#define NE_DISPLAY_HANDLE 0xf0ffu
#define NE_PAINTS  4
#define NE_DIALOGS 8
#define NE_ACCELS  4
#define NE_TIMERS  16
#define NE_LENT    8
/* at most; the tables grow by 16 (ne_grow) */
#define NE_CLASSES 512                  /* Delphi's programs: one for each kind of control */
#define NE_SUBCLASSED 4096              /* ... and every window of theirs subclassed */
#define NE_RESOURCES 512
#define NE_IMAGES  512
#define NE_HEAPS   1024                 /* DGROUP's, its DLLs', global blocks' (OLE 2) */
#define NE_HOOKS   8
#define NE_LOCKED_ICONS 8

/* a block of a local heap (ne_guest_call.c) */
typedef struct {
    uint16_t at, size;              /* place, bytes (a discarded one: 0, 0) */
    uint16_t handle;                /* a moveable one's: its entry's place */
    uint16_t heap;
    uint8_t kind;
} ne_local;

/* Each active BeginPaint has its own PAINTSTRUCT and Win16 far address.
 * A linked list avoids a fixed slot limit and survives nested callbacks. */
typedef struct ne_paint {
    struct ne_paint *next;
    uint32_t guest_ps;
    HWND hwnd;
    PAINTSTRUCT ps;
} ne_paint;

/* the task of a guest without a program (win_ne_host_open): none's */
#define NE_HOST_TASK 0xffffu

typedef struct ne_user {
    struct ne_user *next;
    win_ne_guest_api_context *ctx;
    HTASK task;
    /* its classes: ncls, grown as needed */
    struct {
        char name[32];
        uint32_t proc;
        char menu[32];              /* its menu resource: a name, */
        uint16_t menu_id;           /* or a number */
    } *cls;
    int ncls;
    ne_paint *paints;                   /* active BeginPaint/EndPaint pairs */
    /* the dialog procedures of its dialogs (and the lParam of their
     * WM_INITDIALOG), and those of the dialog being made */
    struct { HWND hwnd; uint32_t proc, param; } dlg[NE_DIALOGS];
    uint32_t pending, pending_param;
    HACCEL accel[NE_ACCELS];        /* destroyed at the end */
    /* its timers with procedures of its own */
    struct { HWND hwnd; UINT id; uint32_t proc; } timer[NE_TIMERS];
    /* windows it subclassed: their procedure (its own), the one before;
     * nsub places, grown as needed */
    struct { HWND hwnd; uint32_t proc; WNDPROC old; } *sub;
    int nsub;
    /* its local heap in DGROUP: blocks (offset, size) */
    /* the local heaps (DGROUP's, its DLLs', those LocalInit made in global
     * blocks): the segment's selector (0: a free place), the heap's place
     * in it, where it grows from (the segment's end as it was); blocks
     * (offset, size) of each; nheaps places, grown as needed */
    struct { uint16_t sel, lo, hi, end; } *heap;
    int nheaps;
    ne_local *local;                /* nlocals of them, grown as needed */
    int nlocals;
    /* native pointers handed to its procedures as guest copies (lParam of
     * WM_CREATE, WM_GETMINMAXINFO ...), for DefWindowProc to take back */
    struct { uint32_t far; void *native; UINT msg; } lent[NE_LENT];
    int lents;
    uint32_t far;                       /* the program's lParam in the message it sends */
    const void *mdi;                    /* the MDICREATESTRUCT WM_MDICREATE makes a child of: */
    uint32_t mdi_far;                   /* the native copy, the program's own */
    /* DOS (ne_guest_int21.c): the DTA (0: the PSP's), whether it had a
     * search, the last error, the environment's block */
    uint32_t dta;
    uint8_t searched;
    uint32_t notify;                    /* TOOLHELP's NotifyRegister: the procedure (ne_guest_sys.c) */
    uint16_t dos_error;
    uint16_t env;
    /* its icons (kind 2) and cursors (1), by number or name: nimages
     * places, grown as needed */
    struct { HANDLE h; uint8_t kind; uint16_t id, inst; char name[32]; } *image;
    int nimages;
    /* its icons and cursors that are locked as global memory (Windows 3.1's
     * are: Delphi reads their bits so): the block, how often */
    struct { HICON icon; uint16_t sel, locks; } locked[NE_LOCKED_ICONS];
    /* ne_guest_kernel.c: the resources it found (FindResource), its error
     * mode. A type can be numeric (type) or user-defined (type_name). */
    struct { uint16_t type, id, inst; char name[32], type_name[16]; } *res;
    int nres;
    uint16_t error_mode;
    uint32_t signal_proc;           /* SetTaskSignalProc's (WINN sends no signals) */
    uint16_t handle_delta;          /* LocalHandleDelta's; 0: the default */
    /* ne_guest_call.c: the clipboard's data it got, copies in its memory
     * (freed as it closes or empties the clipboard) */
    struct { UINT fmt; uint16_t sel; } clip[8];
    /* ne_guest_sys.c: timeSetEvent's procedures, mmio's files (0: none) */
    /* ne_guest_call.c: its hooks (SetWindowsHook(Ex)): the type, its
     * procedure, the task it is for (0 all its own), its number (HHOOK's
     * low word, made one after the other: the later the first called) */
    struct { int16_t type; uint16_t task, id, word_result; uint32_t proc; } hook[NE_HOOKS];
} ne_user;


/* 16 more places, zeroed, for a table of n of size bytes (at most max): the
 * table, moved, or NULL (as it was) */
void *ne_grow(void *table, int *n, uint32_t size, int max);

typedef struct {
    win_ne_guest_api_context *ctx;
    win_ne_regs *cpu;
    int bad;
    uint16_t inst;          /* the module its resources come from: 0 the program's */
} args;

static inline uint16_t rd16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }
static inline uint32_t rd32(const uint8_t *p) { return rd16(p) | (uint32_t)rd16(p + 2) << 16; }
static inline void wr16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static inline void wr32(uint8_t *p, uint32_t v) { wr16(p, (uint16_t)v); wr16(p + 2, (uint16_t)(v >> 16)); }

/* the argument word at SP + off (the first is at 4) */
static inline uint16_t w(args *a, uint32_t off)
{
    uint16_t v = 0;
    if (!win_ne_arg(a->ctx, a->cpu, off, &v))
        a->bad = 1;
    return v;
}

static inline uint32_t dw(args *a, uint32_t off) { return w(a, off) | (uint32_t)w(a, off + 2) << 16; }

/* a Win16 coordinate or size; CW_USEDEFAULT is 8000h there */
static inline int coord(uint16_t v) { return v == 0x8000u ? CW_USEDEFAULT : (int)(int16_t)v; }

/* a name, or an atom (selector 0): a native LPCSTR */
static inline LPCSTR name_or_atom(args *a, uint32_t far, char *buf, uint32_t cap)
{
    if (!(far >> 16))
        return MAKEINTRESOURCE((WORD)far);
    if (!win_ne_string(a->ctx, (uint16_t)(far >> 16), (uint16_t)far, buf, cap)) {
        a->bad = 1;
        buf[0] = 0;
    }
    return buf;
}

/* the program's hInstance (its DGROUP selector, from InitTask): its task */
static inline HINSTANCE instance(ne_user *u, uint16_t h) { return h ? (HINSTANCE)u->task : 0; }

/* Win16 MSG: hwnd, message, wParam (words), lParam, time (dwords), pt */
static inline void msg_to_guest(const MSG *m, uint8_t g[18])
{
    wr16(g, (uint16_t)m->hwnd);
    wr16(g + 2, (uint16_t)m->message);
    wr16(g + 4, (uint16_t)m->wParam);
    wr32(g + 6, (uint32_t)m->lParam);
    wr32(g + 10, m->time);
    wr16(g + 14, (uint16_t)m->pt.x);
    wr16(g + 16, (uint16_t)m->pt.y);
}

static inline int msg_from_guest(args *a, uint32_t far, MSG *m)
{
    uint8_t g[18];
    if (!win_ne_read(a->ctx, (uint16_t)(far >> 16), (uint16_t)far, g, sizeof(g)))
        return a->bad = 1, 0;
    memset(m, 0, sizeof(*m));
    m->hwnd = rd16(g);
    m->message = rd16(g + 2);
    m->wParam = rd16(g + 4);
    m->lParam = (LPARAM)rd32(g + 6);
    m->time = rd32(g + 10);
    m->pt.x = (int16_t)rd16(g + 14);
    m->pt.y = (int16_t)rd16(g + 16);
    return 1;
}

/* ne_guest_user.c: the program of a task; whether a window is of one of
 * its classes (its own procedure) */
ne_user *ne_user_of(HTASK task);
int ne_own_window(ne_user *u, HWND h);
/* ne_guest_call.c: the services the generic way, memory, structures,
 * messages with pointers, timers, subclassing; 1 if it is one of them */
int ne_call(args *a, ne_user *u, uint16_t service, uint32_t *v, int *dword);
void ne_call_end(ne_user *u);
/* ne_guest_shell.c: Win16 SHELL registry and dropped-file operations. */
int ne_shell_registry_service(args *a, unsigned op, uint32_t *v);
int ne_shell_drag_service(args *a, unsigned op, uint32_t *v);
void ne_shell_task_end(HTASK task);
/* ne_guest_call.c: a DDE message's global memory in lParam (WM_DDE_DATA's
 * ...) as the program's own, a copy of WINN's (remove: retrieved) */
uint32_t ne_dde_in(win_ne_guest_api_context *c, ne_user *u, UINT msg, uint32_t lp, int remove);
/* ne_guest_int21.c: KERNEL's DOS functions (OpenFile, GetDOSEnvironment
 * ...) and KEYBOARD's; 1 if it is one of them */
int ne_dos_service(args *a, ne_user *u, uint16_t service, uint32_t *v, int *dword);
/* user/dialog.c: the menu of the dialog made next (its window's then) */
void user_dialog_menu(HMENU menu);
/* user/msg.c: the hooks USER calls (user.h has when), their types' bits */
#ifndef USER_HOOK_BIT
#define USER_HOOK_BIT(type) (1u << ((type) + 1))
#endif
void user_set_hooks(unsigned types, LRESULT (*call)(int type, int code, WPARAM wp, LPARAM lp));
/* ne_guest_int21.c: the DOS environment block, its selector in the PSP */
void ne_environment(win_ne_guest_api_context *ctx, ne_user *u);
/* ne_guest_int21.c: OpenFile's work, the name given (NULL: the
 * program's, its first argument) */
uint16_t ne_open_file(args *a, const char *name);
/* ne_guest_sys.c: TOOLHELP, the native DLLs; 1 if it is one of theirs */
int ne_sys_service(args *a, ne_user *u, uint16_t service, uint32_t *v, int *dword);
/* ... the service of a native DLL's export */
uint16_t win_ne_dll_service(int slot, const struct win_dll_export *e);
/* ne_guest_more.c: the rest of Windows 3.1's KERNEL, USER (installable
 * drivers, the input injected, SystemParametersInfo, the network's: none),
 * SHELL and TOOLHELP; 1 if it is one of them */
int ne_more_service(args *a, ne_user *u, uint16_t service, uint32_t *v, int *dword);
/* ne_guest_win95.c: structures, buffers and memory of Windows 95's entry points */
int ne_win95_service(args *a, ne_user *u, uint16_t service, uint32_t *v, int *dword);
/* RegisterClass's, GetClassInfo's and LoadCursor/LoadIcon/LoadBitmap's
 * (service 0x10ad, 0x10ae, 0x10af) work, their arguments given (the Ex
 * ones too) */
uint16_t ne_register_class(args *a, ne_user *u, uint32_t p);
uint16_t ne_class_info(args *a, ne_user *u, uint16_t inst, uint32_t name_far, uint32_t out);
uint16_t ne_load_image(args *a, ne_user *u, uint16_t service, uint16_t inst, uint32_t far);
/* true for WINN's own handle of a resource (an icon, a cursor, a bitmap, a
 * menu, accelerators): its number, a multiple of 4, may be a block's
 * selector's less its low bits, which FreeResource must not free */
int ne_own_handle(uint16_t h);
/* GlobalLock (LockResource), GlobalUnlock of an icon or a cursor: the
 * selector of its block, 0 if it is none; true if it was a locked one */
uint16_t ne_icon_lock(args *a, ne_user *u, uint16_t icon);
int ne_icon_unlock(args *a, ne_user *u, uint16_t icon);
/* ne_guest_sys.c: the file of Windows' own module h, 0: it is none */
int ne_system_file(uint16_t h, char *path, unsigned size);
/* ne_guest_kernel.c: a program's printers' AbortProcs forgotten */
void win_ne_abort_task_gone(win_ne_guest_api_context *ctx);
void ne_more_end(const win_ne_guest_api_context *ctx);
/* Windows' installable drivers for native code (ddi/windll.h's driver_open
 * ...: ne_guest_sys.c hands them to the DLLs) */
void *win_ne_driver_open(const char *name, const char *section, void *params, uint32_t n);
void win_ne_driver_close(void *driver);
int win_ne_driver_send(void *driver, uint16_t msg, uint32_t l1, uint32_t l2, uint32_t *result);
uint32_t win_ne_driver_alloc(void *driver, uint32_t n, void **at);
/* ne_guest_kernel.c: KERNEL's modules, resources and the rest, GDI's and
 * USER's few left, SHELL; 1 if it is one of them */
int ne_kernel_service(args *a, ne_user *u, uint16_t service, uint32_t *v, int *dword);
/* a procedure of the program with a message, lParam lent as a guest copy
 * when it points to a structure; a native one (DefWindowProc ...) with
 * lParam from the program, a lent copy given back */
LRESULT ne_message(ne_user *u, uint32_t proc, HWND h, UINT msg, WPARAM wp, LPARAM lp);
/* ne_guest_user.c: a native DLL's dialog (COMMDLG's) of the program's
 * template: its module's (inst) resource tpl, or the global block tpl */
int ne_dialog_native(ne_user *u, uint16_t inst, uint32_t tpl, int global, HWND owner,
                     DLGPROC proc, int modeless);
LRESULT ne_defproc(args *a, ne_user *u, LRESULT (WINAPI *fn)(HWND, UINT, WPARAM, LPARAM),
                   HWND h, UINT msg, WPARAM wp, uint32_t lp);
/* the bytes of a program's string with its NUL, 0 (and bad) if it has none */
uint32_t ne_text_size(args *a, uint32_t far);
/* ne_guest_user.c: wsprintf into dst with fmt; the arguments on the stack
 * (list 0) or at list (wvsprintf) */
int ne_format(args *a, uint32_t dst, uint32_t fmt, uint32_t list);

#endif
