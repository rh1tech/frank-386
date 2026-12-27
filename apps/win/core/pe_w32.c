/*
 * pe_w32.c - the rest of Win32s' functions (pe_w32.h's list):
 *
 *  - the Unicode functions made of the ANSI ones: a table of what their
 *    arguments are; the strings go to the ANSI function in the program's
 *    code page, what it filled comes back as Unicode;
 *  - the kernel's objects: events, mutexes, semaphores and mappings, those
 *    with names shared by all programs; file mappings (there is no paging:
 *    a view is a copy of its part of the file, written back), the serial
 *    ports as files (user/comm.c's);
 *  - USER32's scroll and menu information, enumerations, keyboard layouts;
 *    GDI32's metafile records, object types, outline text metrics;
 *    WINSPOOL's printers (WIN.INI's);
 *  - Win32's functions Win32s has not either: a program linked to one runs,
 *    the call fails (ERROR_CALL_NOT_IMPLEMENTED), as it does there.
 *
 * Copyright (c) 2026 murm386 contributors. MIT License.
 */
#include <stdlib.h>
#include <string.h>
#if defined(__arm__) || defined(__thumb__) || defined(WINN_NE_HOST)
#include "wincore.h"
#include "pe_w32.h"
#include "x86bridge.h"
#include "pe_absent.h"

/* user/comm.c, user/keyboard.c, core/print.c */
extern int user_comm_modem(int cid);
extern int user_comm_room(int cid);
extern int user_keyboard_layout(void);
extern void user_set_keyboard_layout(int russian);

#define ARG(i) pe_arg(a, (i))
#define NOINLINE __attribute__((noinline))
#define COMMS 4                      /* COM1 ... COM4 */
#define PE_VIEWS 32

/* a kernel object: a handle's value is its address */
typedef struct pe_object {
    struct pe_object *next;
    uint8_t kind;                   /* PE_H_EVENT ... */
    uint8_t writes;                 /* a mapping: PAGE_READWRITE */
    uint16_t refs;                  /* the handles, a mapping's views */
    int32_t fd;                     /* an event: manual; a semaphore: its most; a mutex: its
                                     * owner's task; a mapping: the file, -1 none */
    uint32_t value;                 /* an event: set; a semaphore: its count; a mutex: how often
                                     * it is owned; a mapping: its size */
    uint32_t linear, raw;           /* a mapping of no file: its memory */
    win_pe_ctx *ctx;                /* a file's mapping: the program with the file */
    char name[1];
} pe_object;

static pe_object *objects;          /* every program's */

typedef struct pe_w32 {
    struct {
        pe_object *map;
        uint32_t at, offset, size;  /* the program's address, the part of the file */
        uint16_t refs;
        uint8_t write;
    } view[PE_VIEWS];
    struct { uint32_t t[5]; uint32_t mask; } comm[COMMS];
} pe_w32;

static pe_w32 *state(win_pe_ctx *ctx)
{
    if (!ctx->w32)
        ctx->w32 = (pe_w32 *)calloc(1, sizeof(pe_w32));
    return ctx->w32;
}

/* a DWORD of the program's at addr (0: none) */
static uint32_t get32(pe_args *a, uint32_t addr)
{
    const uint8_t *p = addr ? (const uint8_t *)pe_buf(a, addr, 4) : NULL;
    return p ? pe_rd32(p) : 0;
}

static void put32(pe_args *a, uint32_t addr, uint32_t v)
{
    uint8_t *p = addr ? (uint8_t *)pe_buf(a, addr, 4) : NULL;
    if (p)
        pe_wr32(p, v);
}

static void put64(pe_args *a, uint32_t addr, uint64_t v)
{
    uint8_t *p = addr ? (uint8_t *)pe_buf(a, addr, 8) : NULL;
    if (p) {
        pe_wr32(p, (uint32_t)v);
        pe_wr32(p + 4, (uint32_t)(v >> 32));
    }
}

static uint32_t failed(pe_args *a, uint32_t error)
{
    a->ctx->last_error = error;
    return 0;
}

/* a name argument as the native functions take it */
static const char *name_arg(pe_args *a, uint32_t v)
{
    return v < 0x10000u ? (const char *)(uintptr_t)v : pe_str(a, v);
}

/* ---------------------------------------------------------------- the functions */

static const struct { uint8_t module; int8_t words; const char *name; } fns[W_COUNT] = {
#define X(module, words, name) { PE_##module, words, #name },
    PE_W32_NLS(X) PE_W32_KERNEL(X) PE_W32_USER(X) PE_W32_GDI(X) PE_W32_SPOOL(X)
#undef X
};

/* The Unicode functions that are the ANSI one with its strings converted:
 * a character for each argument
 *   d  as it is
 *   s  a string (a number below 10000h, NULL)
 *   c  a string whose length is the next argument (-1: up to its NUL)
 *   h  a character
 *   o  a buffer filled, its size the next argument; O: the one before
 *   M  a buffer of MAX_PATH characters
 *   U  a buffer, the next argument points to its size
 *   f  a pointer into the last buffer given back */
static const struct { uint8_t module; const char *name, *spec; } wides[] = {
    { PE_KERNEL32, "AddAtom", "s" }, { PE_KERNEL32, "CopyFile", "ssd" },
    { PE_KERNEL32, "CreateDirectory", "sd" }, { PE_KERNEL32, "CreateEvent", "ddds" },
    { PE_KERNEL32, "CreateFile", "sdddddd" }, { PE_KERNEL32, "CreateFileMapping", "ddddds" },
    { PE_KERNEL32, "CreateMutex", "dds" }, { PE_KERNEL32, "CreateProcess", "ssdddddsdd" },
    { PE_KERNEL32, "CreateSemaphore", "ddds" }, { PE_KERNEL32, "DeleteFile", "s" },
    { PE_KERNEL32, "ExpandEnvironmentStrings", "sod" }, { PE_KERNEL32, "FatalAppExit", "ds" },
    { PE_KERNEL32, "FindAtom", "s" }, { PE_KERNEL32, "FindResource", "dss" },
    { PE_KERNEL32, "FindResourceEx", "dssd" }, { PE_KERNEL32, "GetAtomName", "dod" },
    { PE_KERNEL32, "GetCompressedFileSize", "sd" }, { PE_KERNEL32, "GetComputerName", "Ud" },
    { PE_KERNEL32, "GetCurrentDirectory", "dO" }, { PE_KERNEL32, "GetDateFormat", "dddsod" },
    { PE_KERNEL32, "GetDiskFreeSpace", "sdddd" }, { PE_KERNEL32, "GetDiskFreeSpaceEx", "sddd" },
    { PE_KERNEL32, "GetDriveType", "s" }, { PE_KERNEL32, "GetEnvironmentVariable", "sod" },
    { PE_KERNEL32, "GetFileAttributes", "s" }, { PE_KERNEL32, "GetFileAttributesEx", "sdd" },
    { PE_KERNEL32, "GetFullPathName", "sdOf" }, { PE_KERNEL32, "GetLocaleInfo", "ddod" },
    { PE_KERNEL32, "GetLogicalDriveStrings", "dO" }, { PE_KERNEL32, "GetLongPathName", "sod" },
    { PE_KERNEL32, "GetModuleHandle", "s" }, { PE_KERNEL32, "GetPrivateProfileInt", "ssds" },
    { PE_KERNEL32, "GetPrivateProfileSection", "sods" },
    { PE_KERNEL32, "GetPrivateProfileString", "sssods" }, { PE_KERNEL32, "GetProfileInt", "ssd" },
    { PE_KERNEL32, "GetProfileSection", "sod" }, { PE_KERNEL32, "GetProfileString", "sssod" },
    { PE_KERNEL32, "GetShortPathName", "sod" }, { PE_KERNEL32, "GetSystemDirectory", "od" },
    { PE_KERNEL32, "GetTempFileName", "ssdM" }, { PE_KERNEL32, "GetTempPath", "dO" },
    { PE_KERNEL32, "GetTimeFormat", "dddsod" },
    { PE_KERNEL32, "GetVolumeInformation", "soddddod" },
    { PE_KERNEL32, "GetWindowsDirectory", "od" }, { PE_KERNEL32, "GlobalAddAtom", "s" },
    { PE_KERNEL32, "GlobalFindAtom", "s" }, { PE_KERNEL32, "GlobalGetAtomName", "dod" },
    { PE_KERNEL32, "LoadLibrary", "s" }, { PE_KERNEL32, "LoadLibraryEx", "sdd" },
    { PE_KERNEL32, "MoveFile", "ss" }, { PE_KERNEL32, "MoveFileEx", "ssd" },
    { PE_KERNEL32, "OpenEvent", "dds" }, { PE_KERNEL32, "OpenFileMapping", "dds" },
    { PE_KERNEL32, "OpenMutex", "dds" }, { PE_KERNEL32, "OpenSemaphore", "dds" },
    { PE_KERNEL32, "OutputDebugString", "s" }, { PE_KERNEL32, "RemoveDirectory", "s" },
    { PE_KERNEL32, "SearchPath", "sssdOf" }, { PE_KERNEL32, "SetCurrentDirectory", "s" },
    { PE_KERNEL32, "SetEnvironmentVariable", "ss" }, { PE_KERNEL32, "SetFileAttributes", "sd" },
    { PE_KERNEL32, "SetLocaleInfo", "dds" }, { PE_KERNEL32, "WritePrivateProfileString", "ssss" },
    { PE_KERNEL32, "WriteProfileString", "sss" },
    { PE_USER32, "DrawText", "dcddd" }, { PE_USER32, "DrawTextEx", "dcdddd" },
    { PE_USER32, "FindWindow", "ss" }, { PE_USER32, "FindWindowEx", "ddss" },
    { PE_USER32, "GetClassName", "dod" }, { PE_USER32, "GetClipboardFormatName", "dod" },
    { PE_USER32, "GetDlgItemText", "ddod" }, { PE_USER32, "GetKeyNameText", "dod" },
    { PE_USER32, "GetMenuString", "ddodd" }, { PE_USER32, "GetProp", "ds" },
    { PE_USER32, "GetTabbedTextExtent", "dcddd" }, { PE_USER32, "GetWindowText", "dod" },
    { PE_USER32, "GetWindowTextLength", "d" }, { PE_USER32, "LoadAccelerators", "ds" },
    { PE_USER32, "LoadBitmap", "ds" }, { PE_USER32, "LoadCursor", "ds" },
    { PE_USER32, "LoadIcon", "ds" }, { PE_USER32, "LoadImage", "dsdddd" },
    { PE_USER32, "LoadKeyboardLayout", "sd" }, { PE_USER32, "LoadMenu", "ds" },
    { PE_USER32, "MapVirtualKey", "dd" }, { PE_USER32, "MessageBox", "dssd" },
    { PE_USER32, "MessageBoxEx", "dssdd" }, { PE_USER32, "RegisterClipboardFormat", "s" },
    { PE_USER32, "RegisterWindowMessage", "s" }, { PE_USER32, "RemoveProp", "ds" },
    { PE_USER32, "SetDlgItemText", "dds" }, { PE_USER32, "SetProp", "dsd" },
    { PE_USER32, "SetWindowText", "ds" }, { PE_USER32, "TabbedTextOut", "dddcdddd" },
    { PE_USER32, "VkKeyScan", "h" }, { PE_USER32, "WinHelp", "dsdd" },
    { PE_GDI32, "AddFontResource", "s" }, { PE_GDI32, "CopyMetaFile", "ds" },
    { PE_GDI32, "CreateDC", "sssd" }, { PE_GDI32, "CreateFont", "ddddddddddddds" },
    { PE_GDI32, "CreateIC", "sssd" }, { PE_GDI32, "CreateMetaFile", "s" },
    { PE_GDI32, "CreateScalableFontResource", "dsss" }, { PE_GDI32, "ExtTextOut", "dddddcdd" },
    { PE_GDI32, "GetMetaFile", "s" }, { PE_GDI32, "GetTextExtentExPoint", "dcddddd" },
    { PE_GDI32, "GetTextExtentPoint", "dcdd" }, { PE_GDI32, "GetTextExtentPoint32", "dcdd" },
    { PE_GDI32, "GetTextFace", "ddO" }, { PE_GDI32, "RemoveFontResource", "s" },
    { PE_GDI32, "TextOut", "dddcd" },
    { PE_ADVAPI32, "GetUserName", "Ud" }, { PE_ADVAPI32, "RegCreateKey", "dsd" },
    { PE_ADVAPI32, "RegCreateKeyEx", "dsdsddddd" }, { PE_ADVAPI32, "RegDeleteKey", "ds" },
    { PE_ADVAPI32, "RegDeleteValue", "ds" }, { PE_ADVAPI32, "RegEnumKey", "ddod" },
    { PE_ADVAPI32, "RegEnumKeyEx", "ddUddUdd" }, { PE_ADVAPI32, "RegOpenKey", "dsd" },
    { PE_ADVAPI32, "RegOpenKeyEx", "dsddd" }, { PE_ADVAPI32, "RegQueryInfoKey", "dUdddddddddd" },
    { PE_SHELL32, "DragQueryFile", "ddod" }, { PE_SHELL32, "ExtractIcon", "dsd" },
    { PE_SHELL32, "FindExecutable", "ssM" }, { PE_SHELL32, "ShellAbout", "dssd" },
    { PE_SHELL32, "ShellExecute", "dssssd" },
    { PE_VERSION, "GetFileVersionInfo", "sddd" }, { PE_VERSION, "GetFileVersionInfoSize", "sd" },
    { PE_VERSION, "VerLanguageName", "dod" },
    { PE_WINSPOOL, "OpenPrinter", "sdd" },
};
#define WIDES (sizeof(wides) / sizeof(wides[0]))
#define WIDE_ARGS 14

/* the ANSI functions' services, once looked up (0: not yet) */
static uint16_t wide_service[WIDES];

/* the service of a function of WINN's, -1 none; its arguments' bytes */
static int service_of(int module, const char *name, int *args)
{
    if (module <= PE_GDI32)
        for (unsigned i = 0; i < win_pe_nfns; i++)
            if (win_pe_fns[i].module == module && !strcmp(win_pe_fns[i].name, name)) {
                *args = win_pe_fns[i].args;
                return (int)i;
            }
    for (unsigned i = 0; i < W_COUNT; i++)
        if (fns[i].module == module && !strcmp(fns[i].name, name)) {
            *args = fns[i].words < 0 ? -1 : 4 * fns[i].words;
            return (int)(WIN_PE_SERVICE_W32 + i);
        }
    return win_pe_dll_service(module, name, args);
}

/* the ANSI function of a Unicode one ("CreateFileW"): its service */
static int ansi_of(int module, const char *name, int *args)
{
    char ansi[40];
    size_t n = strlen(name);
    if (n < 2 || n >= sizeof(ansi) || name[n - 1] != 'W')
        return -1;
    memcpy(ansi, name, n + 1);
    ansi[n - 1] = 'A';
    return service_of(module, ansi, args);
}

uint32_t win_pe_w32_proc(win_pe_image *img, int module, const char *name)
{
    for (unsigned i = 0; i < W_COUNT; i++)
        if (fns[i].module == module && !strcmp(fns[i].name, name))
            return win_pe_thunk(img, (uint16_t)(WIN_PE_SERVICE_W32 + i),
                                fns[i].words < 0 ? -1 : 4 * fns[i].words);
    size_t n = strlen(name);
    for (unsigned i = 0; n && name[n - 1] == 'W' && i < WIDES; i++)
        if (wides[i].module == module && !strncmp(wides[i].name, name, n - 1) &&
            !wides[i].name[n - 1])
            return win_pe_thunk(img, (uint16_t)(WIN_PE_SERVICE_WIDE + i),
                                4 * (int)strlen(wides[i].spec));
    return 0;
}

uint32_t win_pe_absent(win_pe_image *img, int module, const char *name)
{
    /* the list: a function's module, the dwords of its arguments (+80h: -1
     * is its failure), its name */
    int args;
    for (const char *p = pe_absent; p[2]; p += strlen(p + 2) + 3)
        if (p[0] - 'A' == module && !strcmp(p + 2, name))
            return win_pe_thunk(img, (uint16_t)(WIN_PE_SERVICE_ABSENT + (uint8_t)p[1] - 0x20u),
                                4 * (((uint8_t)p[1] - 0x20) & 0x7f));
    if (ansi_of(module, name, &args) >= 0 && args >= 0)
        return win_pe_thunk(img, (uint16_t)(WIN_PE_SERVICE_ABSENT + (unsigned)args / 4u), args);
    return 0;
}

const char *win_pe_w32_name(uint16_t service, char *buf, size_t cap)
{
    unsigned i = service - WIN_PE_SERVICE_W32, k = service - WIN_PE_SERVICE_WIDE;
    if (service < WIN_PE_SERVICE_WIDE && i < W_COUNT)
        pe_fmt(buf, cap, "%s.%s", win_pe_module_names[fns[i].module], fns[i].name);
    else if (service < WIN_PE_SERVICE_ABSENT && k < WIDES)
        pe_fmt(buf, cap, "%s.%sW", win_pe_module_names[wides[k].module], wides[k].name);
    else
        pe_fmt(buf, cap, "(not in Win32s)");
    return buf;
}

/* ---------------------------------------------------------------- calls of others */

/* a function (its service) called with n dwords as if the program did: 1,
 * WINX86_SERVICE_EXIT; its result */
static int call(pe_args *a, int service, const uint32_t *args, unsigned n, uint32_t *v)
{
    win_pe_ctx *ctx = a->ctx;
    uint32_t f = service >= 0 ? pe_heap_alloc(ctx, ctx->heap, 4u + 4u * n, 1) : 0;
    uint8_t *p = f ? (uint8_t *)win_pe_ptr(ctx->img, f, 4u + 4u * n) : NULL;
    *v = 0;
    if (!p)
        return 1;
    for (unsigned i = 0; i < n; i++)
        pe_wr32(p + 4 + 4 * i, args[i]);
    int r = win_pe_api(ctx, f, (uint16_t)service, v);
    pe_heap_free(ctx, ctx->heap, f);
    return r;
}

static int call_name(pe_args *a, int module, const char *name, const uint32_t *args, unsigned n,
                     uint32_t *v)
{
    int bytes;
    return call(a, service_of(module, name, &bytes), args, n, v);
}

/* the call as it is to another function: its arguments from the skip-th on */
static int forward(pe_args *a, int module, const char *name, unsigned skip, uint32_t *v)
{
    int bytes, s = service_of(module, name, &bytes);
    *v = 0;
    return s >= 0 ? win_pe_api(a->ctx, a->esp + 4u * skip, (uint16_t)s, v) : 1;
}

/* A Unicode function: a frame of the ANSI one in the program's heap, the
 * strings and buffers after it. */
static NOINLINE int wide_call(pe_args *a, unsigned i, uint32_t *eax)
{
    win_pe_ctx *ctx = a->ctx;
    const char *spec = wides[i].spec;
    unsigned n = (unsigned)strlen(spec);
    uint32_t arg[WIDE_ARGS], len[WIDE_ARGS], at[WIDE_ARGS];
    uint32_t total = 4u + 4u * n;
    if (!wide_service[i]) {
        char ansi[40];
        int bytes;
        pe_fmt(ansi, sizeof(ansi), "%sA", wides[i].name);
        int s = service_of(wides[i].module, ansi, &bytes);
        if (s < 0)
            s = service_of(wides[i].module, wides[i].name, &bytes);
        if (s < 0) {
            *eax = failed(a, ERROR_CALL_NOT_IMPLEMENTED);
            return 1;
        }
        wide_service[i] = (uint16_t)(s + 1);
    }
    for (unsigned k = 0; k < n; k++)
        arg[k] = pe_arg(a, k);
    for (unsigned k = 0; k < n; k++) {      /* the bytes each needs */
        const uint32_t v = arg[k];
        len[k] = at[k] = 0;
        switch (spec[k]) {
        case 's':
            if (v < 0x10000u)
                break;
            /* fall through */
        case 'c': {
            if (!v)
                break;
            uint32_t m = spec[k] == 'c' ? arg[k + 1] : 0xffffffffu;
            if (m == 0xffffffffu) {
                const uint8_t *w;
                for (m = 0; (w = (const uint8_t *)pe_buf(a, v + 2u * m, 2)) != NULL && pe_rd16(w); m++)
                    if (m >= 0x10000u)
                        break;
            }
            len[k] = m < 0x10000u ? m + 1u : 1u;
            break;
        }
        case 'o': len[k] = v ? arg[k + 1] : 0; break;
        case 'O': len[k] = v ? arg[k - 1] : 0; break;
        case 'M': len[k] = v ? 260u : 0; break;
        case 'U': len[k] = v && arg[k + 1] ? get32(a, arg[k + 1]) : 0; break;
        case 'h': arg[k] = (uint8_t)pe_narrow((uint16_t)v); break;
        default: break;
        }
        if (len[k] > 0x10000u)
            len[k] = 0x10000u;
        if (len[k]) {
            at[k] = total;
            total += len[k];
        }
    }
    uint32_t f = a->bad ? 0 : pe_heap_alloc(ctx, ctx->heap, total, 1);
    uint8_t *g = f ? (uint8_t *)win_pe_ptr(ctx->img, f, total) : NULL;
    *eax = 0;
    if (!g) {
        failed(a, ERROR_NOT_ENOUGH_MEMORY);
        return 1;
    }
    for (unsigned k = 0; k < n; k++) {
        const char c = spec[k];
        if (at[k] && (c == 's' || c == 'c')) {
            const uint8_t *w = len[k] > 1u ? (const uint8_t *)pe_buf(a, arg[k], 2u * (len[k] - 1u)) : NULL;
            for (uint32_t j = 0; w && j + 1u < len[k]; j++)
                g[at[k] + j] = (uint8_t)pe_narrow(pe_rd16(w + 2 * j));
        }
        pe_wr32(g + 4 + 4 * k, at[k] ? f + at[k] : arg[k]);
    }
    int r = a->bad ? 1 : win_pe_api(ctx, f, (uint16_t)(wide_service[i] - 1u), eax);
    if (r == 1 && !a->bad) {
        unsigned last = n;
        for (unsigned k = 0; k < n; k++) {
            const char c = spec[k];
            if (at[k] && (c == 'o' || c == 'O' || c == 'M' || c == 'U')) {
                uint32_t m = len[k];        /* to the last NUL (two after a list) */
                while (m && !g[at[k] + m - 1u])
                    m--;
                m = m + 2u < len[k] ? m + 2u : len[k];
                if (m)
                    pe_widen(a, arg[k], (const char *)g + at[k], m);
                last = k;
            }
            if (c == 'f' && arg[k] && last < n) {
                uint32_t p = get32(a, arg[k]) - (f + at[last]);
                if (p < len[last])
                    put32(a, arg[k], arg[last] + 2u * p);
            }
        }
    }
    pe_heap_free(ctx, ctx->heap, f);
    return r;
}

/* ---------------------------------------------------------------- objects */

static pe_object *object_new(uint8_t kind, const char *name, int32_t fd, uint32_t value)
{
    pe_object *o = (pe_object *)win_alloc((uint32_t)(sizeof(pe_object) + strlen(name)));
    if (!o)
        return NULL;
    memset(o, 0, sizeof(*o));
    strcpy(o->name, name);
    o->kind = kind;
    o->fd = fd;
    o->value = value;
    o->next = objects;
    objects = o;
    return o;
}

static pe_object *object_named(const char *name)
{
    pe_object *o = objects;
    while (o && strcmp(o->name, name))
        o = o->next;
    return o;
}

/* a file of the program's closed when no handle and no mapping has it */
static void file_done(win_pe_ctx *ctx, int32_t fd)
{
    for (int i = 0; i < PE_HANDLES; i++)
        if (ctx->handle[i].kind == PE_H_FILE && ctx->handle[i].fd == fd)
            return;
    for (const pe_object *o = objects; o; o = o->next)
        if (o->kind == PE_H_MAPPING && o->fd == fd)
            return;
    _lclose((HFILE)fd);
}

static void object_release(win_pe_ctx *ctx, pe_object *o)
{
    if (--o->refs)
        return;
    for (pe_object **p = &objects; *p; p = &(*p)->next)
        if (*p == o) {
            *p = o->next;
            break;
        }
    if (o->kind == PE_H_MAPPING && o->linear)
        ctx->img->io.free(ctx->img->opaque, o->raw);
    if (o->kind == PE_H_MAPPING && o->fd >= 0)
        file_done(ctx, o->fd);
    win_free(o);
}

static int object_kind(uint8_t kind)
{
    return kind == PE_H_EVENT || kind == PE_H_MUTEX || kind == PE_H_SEMAPHORE || kind == PE_H_MAPPING;
}

static pe_object *object_of(win_pe_ctx *ctx, uint32_t h, uint8_t kind)
{
    int i = pe_handle_index(ctx, h, kind);
    if (i < 0) {
        ctx->last_error = ERROR_INVALID_HANDLE;
        return NULL;
    }
    return (pe_object *)(uintptr_t)ctx->handle[i].value;
}

/* CreateX (make) or OpenX of a kind: the object of the name, or a new one;
 * a handle of it (0: the last error says why) */
static uint32_t object_open(pe_args *a, uint8_t kind, uint32_t name, int make, int32_t fd,
                            uint32_t value, int *made)
{
    win_pe_ctx *ctx = a->ctx;
    const char *s = name ? pe_str(a, name) : "";
    if (!s || strlen(s) >= 260u)
        return failed(a, ERROR_INVALID_PARAMETER);
    pe_object *o = *s ? object_named(s) : NULL;
    if (made)
        *made = !o;
    if (o && o->kind != kind)
        return failed(a, ERROR_INVALID_HANDLE);
    if (!o && !make)
        return failed(a, ERROR_FILE_NOT_FOUND);
    const int existed = o != NULL;
    if (!o && (o = object_new(kind, s, fd, value)) == NULL)
        return failed(a, ERROR_NOT_ENOUGH_MEMORY);
    o->refs++;
    int i = pe_new_handle(ctx, kind, 0, (uint32_t)(uintptr_t)o);
    if (i < 0) {
        object_release(ctx, o);
        return failed(a, ERROR_TOO_MANY_OPEN_FILES);
    }
    if (make)
        ctx->last_error = existed ? ERROR_ALREADY_EXISTS : 0;
    return PE_HANDLE(i);
}

int pe_signaled(win_pe_ctx *ctx, uint32_t h, int take)
{
    uint32_t i = h - PE_HANDLE(0);
    if (h == CURRENT_PROCESS || h == CURRENT_THREAD)
        return 0;
    if (i >= PE_HANDLES || !ctx->handle[i].kind)
        return -1;
    pe_object *o = object_kind(ctx->handle[i].kind) ? (pe_object *)(uintptr_t)ctx->handle[i].value : NULL;
    switch (ctx->handle[i].kind) {
    case PE_H_EVENT:
        if (!o->value)
            return 0;
        if (!o->fd && take)                 /* auto-reset */
            o->value = 0;
        return 1;
    case PE_H_SEMAPHORE:
        if (!o->value)
            return 0;
        if (take)
            o->value--;
        return 1;
    case PE_H_MUTEX:
        if (o->value && o->fd != (int32_t)ctx->task)
            return 0;
        if (take) {
            o->fd = (int32_t)ctx->task;
            o->value++;
        }
        return 1;
    case PE_H_PROCESS:                      /* the task it started: gone */
        return !ctx->handle[i].value || !IsTask((HTASK)ctx->handle[i].value);
    default:
        return 1;
    }
}

int pe_shared(win_pe_ctx *ctx, uint32_t h)
{
    uint32_t i = h - PE_HANDLE(0);
    if (i >= PE_HANDLES)
        return 0;
    return ctx->handle[i].kind == PE_H_PROCESS ||
           (object_kind(ctx->handle[i].kind) &&
            ((const pe_object *)(uintptr_t)ctx->handle[i].value)->name[0]);
}

void pe_set_event(win_pe_ctx *ctx, uint32_t h)
{
    int i = pe_handle_index(ctx, h, PE_H_EVENT);
    if (i >= 0)
        ((pe_object *)(uintptr_t)ctx->handle[i].value)->value = 1;
}

static uint32_t close_handle(win_pe_ctx *ctx, uint32_t h)
{
    uint32_t i = h - PE_HANDLE(0);
    if (h == CURRENT_PROCESS || h == CURRENT_THREAD)
        return 1;
    if (i >= PE_HANDLES || !ctx->handle[i].kind) {
        ctx->last_error = ERROR_INVALID_HANDLE;
        return 0;
    }
    const uint8_t kind = ctx->handle[i].kind;
    const int32_t fd = ctx->handle[i].fd;
    if (kind == PE_H_STD)
        return 1;
    if (kind == PE_H_FIND || kind == PE_H_HEAP || kind == PE_H_PRINTER)
        return 0;                           /* not theirs to close */
    ctx->handle[i].kind = PE_H_FREE;
    if (kind == PE_H_FILE) {
        file_done(ctx, fd);
    } else if (kind == PE_H_COMM) {
        for (int k = 0; k < PE_HANDLES; k++)
            if (ctx->handle[k].kind == PE_H_COMM && ctx->handle[k].fd == fd)
                return 1;
        CloseComm((int)fd);
    } else if (object_kind(kind)) {
        object_release(ctx, (pe_object *)(uintptr_t)ctx->handle[i].value);
    }
    return 1;
}

static uint32_t duplicate(pe_args *a)
{
    win_pe_ctx *ctx = a->ctx;
    uint32_t h = ARG(1), i = h - PE_HANDLE(0), to = ARG(3), copy = h;
    if (h != CURRENT_PROCESS && h != CURRENT_THREAD) {
        if (i >= PE_HANDLES || !ctx->handle[i].kind)
            return failed(a, ERROR_INVALID_HANDLE);
        const uint8_t kind = ctx->handle[i].kind;
        const int own = kind == PE_H_FILE || kind == PE_H_COMM || kind == PE_H_PROCESS || object_kind(kind);
        if (own && !(ARG(6) & 1u)) {        /* DUPLICATE_CLOSE_SOURCE: the same one */
            int k = pe_new_handle(ctx, kind, ctx->handle[i].fd, ctx->handle[i].value);
            if (k < 0)
                return failed(a, ERROR_TOO_MANY_OPEN_FILES);
            if (object_kind(kind))
                ((pe_object *)(uintptr_t)ctx->handle[i].value)->refs++;
            copy = PE_HANDLE(k);
        }
    }
    put32(a, to, copy);
    return 1;
}

NOINLINE int pe_objects(pe_args *a, uint16_t service, uint32_t *v)
{
    win_pe_ctx *ctx = a->ctx;
    pe_object *o;
    int made;
    *v = 0;
    switch (service) {
    case PEF_CreateEventA:                  /* (security, manual, set, name) */
        *v = object_open(a, PE_H_EVENT, ARG(3), 1, ARG(1) != 0, ARG(2) != 0, NULL);
        break;
    case PEF_CreateMutexA:                  /* (security, owned, name) */
        *v = object_open(a, PE_H_MUTEX, ARG(2), 1, 0, 0, &made);
        if (*v && made && ARG(1))
            pe_signaled(ctx, *v, 1);
        break;
    case PEF_CreateSemaphoreA:              /* (security, count, most, name) */
        *v = object_open(a, PE_H_SEMAPHORE, ARG(3), 1, (int32_t)ARG(2), ARG(1), NULL);
        break;
    case PEF_SetEvent:
    case PEF_ResetEvent:
        if ((o = object_of(ctx, ARG(0), PE_H_EVENT)) != NULL) {
            o->value = service == PEF_SetEvent;
            *v = 1;
        }
        break;
    case PEF_PulseEvent: *v = object_of(ctx, ARG(0), PE_H_EVENT) != NULL; break;
    case PEF_ReleaseMutex:
        if ((o = object_of(ctx, ARG(0), PE_H_MUTEX)) == NULL)
            break;
        if (!o->value || o->fd != (int32_t)ctx->task) {
            failed(a, 288);                 /* ERROR_NOT_OWNER */
            break;
        }
        o->value--;
        *v = 1;
        break;
    case PEF_ReleaseSemaphore:
        if ((o = object_of(ctx, ARG(0), PE_H_SEMAPHORE)) == NULL)
            break;
        if (ARG(1) > (uint32_t)o->fd - o->value) {
            failed(a, 298);                 /* ERROR_TOO_MANY_POSTS */
            break;
        }
        put32(a, ARG(2), o->value);
        o->value += ARG(1);
        *v = 1;
        break;
    case PEF_DuplicateHandle: *v = duplicate(a); break;
    case PEF_CloseHandle: *v = close_handle(ctx, ARG(0)); break;
    default:
        return 0;
    }
    return 1;
}

/* ---------------------------------------------------------------- mappings */

/* n bytes of a file at offset, in (write 0) or out; its position is kept */
static int file_part(int32_t fd, uint32_t offset, uint8_t *p, uint32_t n, int write)
{
    const LONG was = _llseek((HFILE)fd, 0, 1);
    int ok = _llseek((HFILE)fd, (LONG)offset, 0) == (LONG)offset;
    while (ok && n) {
        const LONG k = (LONG)(n < 0x8000u ? n : 0x8000u);
        const LONG r = write ? _hwrite((HFILE)fd, p, k) : _hread((HFILE)fd, p, k);
        if (r != k) {
            ok = !write && r >= 0;          /* past its end: zeros */
            break;
        }
        p += k;
        n -= (uint32_t)k;
    }
    _llseek((HFILE)fd, was, 0);
    return ok;
}

static uint32_t file_size(int32_t fd)
{
    const LONG was = _llseek((HFILE)fd, 0, 1), end = _llseek((HFILE)fd, 0, 2);
    _llseek((HFILE)fd, was, 0);
    return end < 0 ? 0 : (uint32_t)end;
}

/* CreateFileMapping(file, security, protection, size high, low, name) */
static uint32_t mapping_new(pe_args *a)
{
    win_pe_ctx *ctx = a->ctx;
    const uint32_t file = ARG(0), prot = ARG(2) & 0xffu;
    uint32_t size = ARG(4);
    const int writes = prot == 4u || prot == 0x40u;     /* PAGE_READWRITE */
    int32_t fd = -1;
    if (ARG(3))
        return failed(a, ERROR_NOT_ENOUGH_MEMORY);
    if (file != 0xffffffffu) {
        int i = pe_handle_index(ctx, file, PE_H_FILE);
        if (i < 0)
            return failed(a, ERROR_INVALID_HANDLE);
        fd = ctx->handle[i].fd;
        const uint32_t now = file_size(fd);
        if (!size)
            size = now;
        if (!size)
            return failed(a, 1006);         /* ERROR_FILE_INVALID: an empty one */
        if (size > now) {
            const uint8_t zero = 0;         /* the file grows to it */
            if (!writes || !file_part(fd, size - 1u, (uint8_t *)(uintptr_t)&zero, 1, 1))
                return failed(a, ERROR_ACCESS_DENIED);
        }
    } else if (!size) {
        return failed(a, ERROR_INVALID_PARAMETER);
    }
    int made;
    uint32_t h = object_open(a, PE_H_MAPPING, ARG(5), 1, fd, size, &made);
    if (!h || !made)
        return h;
    pe_object *o = object_of(ctx, h, PE_H_MAPPING);
    o->writes = (uint8_t)writes;
    o->ctx = ctx;
    if (fd < 0) {                           /* memory every program with its name has */
        uint32_t base = win_pe_alloc(ctx->img, (size + 0xfffu) & ~0xfffu, 4096, PE_MEM_OTHER);
        if (!base || !win_pe_mem_take(ctx->img, base, &o->raw)) {
            close_handle(ctx, h);
            return failed(a, ERROR_NOT_ENOUGH_MEMORY);
        }
        o->linear = base + ctx->img->flat;
    }
    return h;
}

/* MapViewOfFile(mapping, access, offset high, low, bytes) */
static uint32_t view_map(pe_args *a)
{
    win_pe_ctx *ctx = a->ctx;
    pe_w32 *w = state(ctx);
    pe_object *o = object_of(ctx, ARG(0), PE_H_MAPPING);
    const uint32_t offset = ARG(3);
    uint32_t n = ARG(4);
    const uint8_t write = (ARG(1) & 2u) != 0;           /* FILE_MAP_WRITE */
    if (!o || !w)
        return 0;
    if (ARG(2) || offset >= o->value || n > o->value - offset || (offset & 0xfffu))
        return failed(a, ERROR_INVALID_PARAMETER);
    if (write && !o->writes)
        return failed(a, ERROR_ACCESS_DENIED);
    if (!n)
        n = o->value - offset;
    int slot = -1;
    for (int i = 0; i < PE_VIEWS; i++) {
        if (!w->view[i].refs) {
            if (slot < 0)
                slot = i;
        } else if (w->view[i].map == o && offset >= w->view[i].offset &&
                   offset - w->view[i].offset + n <= w->view[i].size &&
                   (offset == w->view[i].offset || o->linear)) {
            w->view[i].refs++;              /* the part there already */
            w->view[i].write |= write;
            return w->view[i].at + (offset - w->view[i].offset);
        }
    }
    if (slot < 0)
        return failed(a, ERROR_NOT_ENOUGH_MEMORY);
    uint32_t at;
    if (o->linear) {
        at = o->linear - ctx->img->flat;
        if (!win_pe_mem_put(ctx->img, at, (o->value + 0xfffu) & ~0xfffu, o->raw))
            return failed(a, ERROR_NOT_ENOUGH_MEMORY);
        w->view[slot].offset = 0;
        w->view[slot].size = o->value;
    } else {
        at = win_pe_alloc(ctx->img, (n + 0xfffu) & ~0xfffu, 4096, PE_MEM_OTHER);
        if (!at)
            return failed(a, ERROR_NOT_ENOUGH_MEMORY);
        if (!file_part(o->fd, offset, (uint8_t *)win_pe_ptr(ctx->img, at, n), n, 0)) {
            win_pe_free(ctx->img, at);
            return failed(a, 1006);
        }
        w->view[slot].offset = offset;
        w->view[slot].size = n;
    }
    o->refs++;
    w->view[slot].map = o;
    w->view[slot].at = at;
    w->view[slot].refs = 1;
    w->view[slot].write = write;
    return at + (o->linear ? offset : 0);
}

/* what a view changed, into its file */
static int view_flush(win_pe_ctx *ctx, int i)
{
    pe_w32 *w = ctx->w32;
    const pe_object *o = w->view[i].map;
    if (o->linear || !w->view[i].write)
        return 1;
    uint8_t *p = (uint8_t *)win_pe_ptr(ctx->img, w->view[i].at, w->view[i].size);
    return p && file_part(o->fd, w->view[i].offset, p, w->view[i].size, 1);
}

static int view_of(win_pe_ctx *ctx, uint32_t at)
{
    const pe_w32 *w = ctx->w32;
    for (int i = 0; w && i < PE_VIEWS; i++)
        if (w->view[i].refs && at - w->view[i].at < w->view[i].size)
            return i;
    return -1;
}

static void view_unmap(win_pe_ctx *ctx, int i)
{
    pe_w32 *w = ctx->w32;
    pe_object *o = w->view[i].map;
    uint32_t raw;
    if (--w->view[i].refs)
        return;
    view_flush(ctx, i);
    if (o->linear)
        win_pe_mem_take(ctx->img, w->view[i].at, &raw);
    else
        win_pe_free(ctx->img, w->view[i].at);
    object_release(ctx, o);
}

void win_pe_w32_end(win_pe_ctx *ctx)
{
    pe_w32 *w = ctx->w32;
    for (int i = 0; w && i < PE_VIEWS; i++)
        if (w->view[i].refs) {
            w->view[i].refs = 1;
            view_unmap(ctx, i);
        }
    for (int i = 0; i < PE_HANDLES; i++) {
        const uint8_t kind = ctx->handle[i].kind;
        if (kind == PE_H_FILE || kind == PE_H_COMM || object_kind(kind))
            close_handle(ctx, PE_HANDLE(i));
    }
    for (pe_object *o = objects; o; o = o->next)
        if (o->kind == PE_H_MUTEX && o->fd == (int32_t)ctx->task)
            o->value = 0;                   /* abandoned */
    free(w);
    ctx->w32 = NULL;
}

/* ---------------------------------------------------------------- serial ports */

static int comm_slot(int cid) { return cid & (COMMS - 1); }

uint32_t pe_comm_open(win_pe_ctx *ctx, const char *name)
{
    char port[8];
    if (!strncmp(name, "\\\\.\\", 4))
        name += 4;
    lstrcpyn(port, name, 4);
    size_t n = strlen(name);
    if (lstrcmpi(port, "COM") || name[3] < '1' || name[3] > '9' || n > 5u || (n == 5u && name[4] != ':'))
        return 0;
    pe_w32 *w = state(ctx);
    lstrcpyn(port, name, 5);
    int cid = w ? OpenComm(port, 4096, 4096) : -1;
    if (cid < 0) {
        ctx->last_error = cid == IE_OPEN ? ERROR_ACCESS_DENIED : ERROR_FILE_NOT_FOUND;
        return 0xffffffffu;
    }
    int i = pe_new_handle(ctx, PE_H_COMM, cid, 0);
    if (i < 0) {
        CloseComm(cid);
        ctx->last_error = ERROR_TOO_MANY_OPEN_FILES;
        return 0xffffffffu;
    }
    memset(&w->comm[comm_slot(cid)], 0, sizeof(w->comm[0]));
    SetCommEventMask(cid, 0);
    ctx->last_error = 0;
    return PE_HANDLE(i);
}

/* the other tasks run while the program waits: 0, WINX86_SERVICE_EXIT */
static int wait_turn(win_pe_ctx *ctx)
{
    if (ctx->yield && ctx->yield()) {
        ctx->stopped = 1;
        return WINX86_SERVICE_EXIT;
    }
    if (win_sys.input && win_sys.input->idle)
        win_sys.input->idle();
    return 0;
}

int pe_comm_io(win_pe_ctx *ctx, int i, int write, int now, uint8_t *p, uint32_t n,
               uint32_t *got)
{
    const int cid = (int)ctx->handle[i].fd;
    const uint32_t *t = ctx->w32->comm[comm_slot(cid)].t;
    /* COMMTIMEOUTS: between two bytes, all of it a byte and constant (read,
     * write) */
    const uint32_t each = write ? t[3] : t[1], fixed = write ? t[4] : t[2];
    const int at_once = !write && t[0] == 0xffffffffu;
    const uint32_t most = (each == 0xffffffffu ? 0 : each * n) + fixed;
    const DWORD start = GetTickCount();
    DWORD last = start;
    uint32_t done = 0;
    while (n) {
        uint32_t k = n - done;
        const uint32_t room = write ? (uint32_t)user_comm_room(cid) : 0x4000u;
        if (k > room)
            k = room;
        int r = !k ? 0 : write ? WriteComm(cid, p + done, (int)k) : ReadComm(cid, p + done, (int)k);
        if (r) {
            done += (uint32_t)(r < 0 ? -r : r);
            last = GetTickCount();
        }
        const DWORD at = GetTickCount();
        if (done >= n || now || (at_once && (done || !fixed)) ||
            ((each || fixed) && at - start >= most) ||
            (!write && !at_once && t[0] && done && at - last > t[0]))
            break;
        if ((r = wait_turn(ctx)) != 0)
            return r;
    }
    *got = done;
    return 1;
}

/* Win32's DCB (28 bytes) and Windows 3.1's */
static void dcb_out(uint8_t *g, const DCB *d)
{
    static const struct { UINT cbr; DWORD baud; } rates[] = {
        { CBR_110, 110 }, { CBR_300, 300 }, { CBR_600, 600 }, { CBR_1200, 1200 },
        { CBR_2400, 2400 }, { CBR_4800, 4800 }, { CBR_9600, 9600 }, { CBR_14400, 14400 },
        { CBR_19200, 19200 }, { CBR_38400, 38400 }, { CBR_56000, 56000 }, { CBR_128000, 128000 },
        { CBR_256000, 256000 },
    };
    DWORD baud = d->BaudRate;
    for (unsigned i = 0; i < sizeof(rates) / sizeof(rates[0]); i++)
        if (rates[i].cbr == d->BaudRate)
            baud = rates[i].baud;
    memset(g, 0, 28);
    pe_wr32(g, 28);
    pe_wr32(g + 4, baud);
    pe_wr32(g + 8, 1u | (uint32_t)d->fParity << 1 | (uint32_t)d->fOutxCtsFlow << 2 |
                   (uint32_t)d->fOutxDsrFlow << 3 |
                   (d->fDtrDisable ? 0u : d->fDtrflow ? 2u : 1u) << 4 | (uint32_t)d->fOutX << 8 |
                   (uint32_t)d->fInX << 9 | (uint32_t)d->fPeChar << 10 | (uint32_t)d->fNull << 11 |
                   (d->fRtsDisable ? 0u : d->fRtsflow ? 2u : 1u) << 12);
    pe_wr16(g + 14, (uint16_t)d->XonLim);
    pe_wr16(g + 16, (uint16_t)d->XoffLim);
    g[18] = d->ByteSize;
    g[19] = d->Parity;
    g[20] = d->StopBits;
    g[21] = (uint8_t)d->XonChar;
    g[22] = (uint8_t)d->XoffChar;
    g[23] = (uint8_t)d->PeChar;
    g[24] = (uint8_t)d->EofChar;
    g[25] = (uint8_t)d->EvtChar;
}

static void dcb_in(const uint8_t *g, DCB *d)
{
    const uint32_t f = pe_rd32(g + 8), dtr = f >> 4 & 3u, rts = f >> 12 & 3u;
    d->BaudRate = pe_rd32(g + 4);
    d->fBinary = 1;
    d->fParity = f >> 1 & 1u;
    d->fOutxCtsFlow = f >> 2 & 1u;
    d->fOutxDsrFlow = f >> 3 & 1u;
    d->fDtrDisable = !dtr;
    d->fDtrflow = dtr == 2u;
    d->fOutX = f >> 8 & 1u;
    d->fInX = f >> 9 & 1u;
    d->fPeChar = f >> 10 & 1u;
    d->fNull = f >> 11 & 1u;
    d->fRtsDisable = !rts;
    d->fRtsflow = rts == 2u;
    d->XonLim = pe_rd16(g + 14);
    d->XoffLim = pe_rd16(g + 16);
    d->ByteSize = g[18];
    d->Parity = g[19];
    d->StopBits = g[20];
    d->XonChar = (char)g[21];
    d->XoffChar = (char)g[22];
    d->PeChar = (char)g[23];
    d->EofChar = (char)g[24];
    d->EvtChar = (char)g[25];
}

/* BuildCommDCB: "9600,n,8,1", "COM1: baud=9600 parity=n data=8 stop=1" */
static uint32_t dcb_build(pe_args *a)
{
    const char *s = pe_str(a, ARG(0));
    uint8_t *g = (uint8_t *)pe_buf(a, ARG(1), 28);
    char v[4][8] = { "9600", "n", "8", "1" }, spec[48];
    if (!s || !g)
        return 0;
    const char *colon = strchr(s, ':');
    if (colon)
        s = colon + 1;
    for (int k = 0; *s; k++) {
        while (*s == ' ' || *s == ',')
            s++;
        const char *q = s;
        int to = k;
        while (*q && *q != ' ' && *q != ',' && *q != '=')
            q++;
        if (*q == '=') {
            to = (*s | 0x20) == 'b' ? 0 : (*s | 0x20) == 'p' ? 1 : (*s | 0x20) == 'd' ? 2 :
                 (*s | 0x20) == 's' ? 3 : 4;
            if ((s[0] | 0x20) == 'd' && (s[1] | 0x20) == 't')
                to = 4;                     /* dtr= */
            s = ++q;
            while (*q && *q != ' ' && *q != ',')
                q++;
        }
        if (to < 4 && q > s)
            pe_fmt(v[to], sizeof(v[to]), "%.*s", (int)(q - s), s);
        s = q;
    }
    DCB d;
    pe_fmt(spec, sizeof(spec), "COM1:%s,%s,%s,%s", v[0], v[1], v[2], v[3]);
    if (BuildCommDCB(spec, &d))
        return failed(a, ERROR_INVALID_PARAMETER);
    d.XonChar = 0x11;
    d.XoffChar = 0x13;
    dcb_out(g, &d);
    return 1;
}

static NOINLINE int comm(pe_args *a, unsigned fn, uint32_t *v)
{
    win_pe_ctx *ctx = a->ctx;
    if (fn == W_BuildCommDCBA) {
        *v = dcb_build(a);
        return 1;
    }
    int i = pe_handle_index(ctx, ARG(0), PE_H_COMM);
    if (i < 0) {
        *v = failed(a, ERROR_INVALID_HANDLE);
        return 1;
    }
    const int cid = (int)ctx->handle[i].fd;
    uint32_t *t = ctx->w32->comm[comm_slot(cid)].t, *mask = &ctx->w32->comm[comm_slot(cid)].mask;
    uint32_t r = 1;
    DCB d;
    COMSTAT st;
    switch (fn) {
    case W_GetCommState: {
        uint8_t *g = (uint8_t *)pe_buf(a, ARG(1), 28);
        r = g && !GetCommState(cid, &d);
        if (r)
            dcb_out(g, &d);
        break;
    }
    case W_SetCommState: {
        const uint8_t *g = (const uint8_t *)pe_buf(a, ARG(1), 28);
        r = g && !GetCommState(cid, &d);
        if (r) {
            dcb_in(g, &d);
            r = !SetCommState(&d);
            if (!r)
                failed(a, ERROR_INVALID_PARAMETER);
        }
        break;
    }
    case W_SetupComm: break;                /* its queues are made */
    case W_PurgeComm:
        if (ARG(1) & 5u)                    /* PURGE_TXABORT, _TXCLEAR */
            FlushComm(cid, 0);
        if (ARG(1) & 10u)
            FlushComm(cid, 1);
        break;
    case W_GetCommTimeouts:
    case W_SetCommTimeouts: {
        uint8_t *g = (uint8_t *)pe_buf(a, ARG(1), 20);
        for (int k = 0; g && k < 5; k++)
            if (fn == W_SetCommTimeouts)
                t[k] = pe_rd32(g + 4 * k);
            else
                pe_wr32(g + 4 * k, t[k]);
        r = g != NULL;
        break;
    }
    case W_ClearCommError: {
        const int e = GetCommError(cid, &st);
        put32(a, ARG(1), (uint32_t)e);
        put32(a, ARG(2), st.status);
        if (ARG(2)) {
            put32(a, ARG(2) + 4u, st.cbInQue);
            put32(a, ARG(2) + 8u, st.cbOutQue);
        }
        break;
    }
    case W_EscapeCommFunction: {
        const uint32_t f = ARG(1);          /* 8, 9: SETBREAK, CLRBREAK */
        r = f == 8u ? !SetCommBreak(cid) : f == 9u ? !ClearCommBreak(cid) :
            f && f <= RESETDEV ? !EscapeCommFunction(cid, (int)f) : 0;
        break;
    }
    case W_SetCommBreak: r = !SetCommBreak(cid); break;
    case W_ClearCommBreak: r = !ClearCommBreak(cid); break;
    case W_TransmitCommChar: r = !TransmitCommChar(cid, (char)ARG(1)); break;
    case W_GetCommModemStatus: put32(a, ARG(1), (uint32_t)user_comm_modem(cid) & 0xf0u); break;
    case W_GetCommMask: put32(a, ARG(1), *mask); break;
    case W_SetCommMask:
        *mask = ARG(1);
        r = SetCommEventMask(cid, ARG(1)) != NULL;
        break;
    case W_WaitCommEvent:
        for (;;) {
            const UINT e = GetCommEventMask(cid, (int)*mask) & *mask;
            if (e || !*mask) {
                put32(a, ARG(1), e);
                break;
            }
            const int s = wait_turn(ctx);
            if (s)
                return s;
        }
        break;
    case W_GetCommProperties: {
        uint8_t *g = (uint8_t *)pe_buf(a, ARG(1), 64);
        if (!g)
            break;
        memset(g, 0, 64);
        pe_wr16(g, 64);
        pe_wr16(g + 2, 2);
        pe_wr32(g + 4, 1);                  /* SP_SERIALCOMM */
        pe_wr32(g + 20, 0x20000);           /* BAUD_115200 */
        pe_wr32(g + 24, 1);                 /* PST_RS232 */
        pe_wr32(g + 28, 0xff);
        pe_wr32(g + 32, 0x7f);
        pe_wr32(g + 36, 0x2ffff);
        pe_wr16(g + 40, 0x0f);
        pe_wr16(g + 42, 0x1f07);
        pe_wr32(g + 44, 4096);
        pe_wr32(g + 48, 4096);
        break;
    }
    }
    *v = r;
    return 1;
}

/* ---------------------------------------------------------------- KERNEL32 */

static int find_one(const char *name, WINFIND_N *e)
{
    size_t n = strlen(name);
    memset(e, 0, sizeof(*e));
    if (!n || strchr(name, '*') || strchr(name, '?'))
        return 0;
    if (name[n - 1] == '\\' || name[n - 1] == ':') {    /* a root: a directory */
        e->attr = 0x10;
        return 1;
    }
    return WinFindFilesN(name, 0x37, e, 1) > 0;
}

/* the times, and the size where they are asked for */
static void times_out(uint8_t *g, const WINFIND_N *e)
{
    const uint64_t t = pe_ft_of_dos(e->date, e->time);
    for (int i = 0; i < 3; i++) {
        pe_wr32(g + 8 * i, (uint32_t)t);
        pe_wr32(g + 8 * i + 4, (uint32_t)(t >> 32));
    }
}

/* a string for a procedure of the program's, in its heap */
static uint32_t lend(pe_args *a, const char *s, int wide)
{
    win_pe_ctx *ctx = a->ctx;
    if (!wide)
        return pe_strdup(ctx, s);
    const uint32_t n = (uint32_t)strlen(s) + 1u;
    uint32_t p = pe_heap_alloc(ctx, ctx->heap, 2u * n, 0);
    if (p)
        pe_widen(a, p, s, n);
    return p;
}

static int going(const win_pe_ctx *ctx) { return !ctx->dead && !ctx->exited && !ctx->stopped; }

/* EnumResourceTypes, -Names, -Languages: level 0, 1, 2 */
static uint32_t resources(pe_args *a, int level, int wide)
{
    win_pe_ctx *ctx = a->ctx;
    const int m = pe_module_index(ctx, ARG(0));
    const uint32_t proc = ARG(level + 1), lp = ARG(level + 2);
    char *key[2] = { NULL, NULL };
    uint32_t r = 1, id;
    char text[128];
    if (m < 0 || !proc)
        return failed(a, ERROR_INVALID_PARAMETER);
    for (int k = 0; k < level; k++) {
        const uint32_t v = ARG(k + 1);
        if (v >= 0x10000u && wide)
            key[k] = pe_narrow_str(a, v, -1, NULL);
        else
            key[k] = (char *)(uintptr_t)name_arg(a, v);
        if (v && !key[k])
            r = 0;
    }
    unsigned i = 0;
    for (; r && going(ctx) && win_pe_resource_at(ctx->img, m, level, key[0], key[1], i, &id, text,
                                                 sizeof(text)); i++) {
        const uint32_t s = text[0] ? lend(a, text, wide) : 0;
        uint32_t args[5], n = 0;
        args[n++] = ARG(0);
        for (int k = 0; k < level; k++)
            args[n++] = ARG(k + 1);
        args[n++] = s ? s : id;
        args[n++] = lp;
        r = win_pe_call(ctx, proc, args, (int)n, NULL, 0, NULL);
        if (s)
            pe_heap_free(ctx, ctx->heap, s);
    }
    if (!i)
        ctx->last_error = level ? 1814 : 1812;  /* ERROR_RESOURCE_NAME_NOT_FOUND, _DATA_ */
    for (int k = 0; wide && k < level; k++)
        if ((uintptr_t)key[k] >= 0x10000u)
            win_free(key[k]);
    return i && r;
}

/* FindFirstFileW, FindNextFileW: the ANSI ones' WIN32_FIND_DATA as Unicode's */
static int find_wide(pe_args *a, int first, uint32_t *v)
{
    win_pe_ctx *ctx = a->ctx;
    uint32_t args[2] = { ARG(0), pe_heap_alloc(ctx, ctx->heap, 320, 1) };
    char *name = first ? pe_narrow_str(a, args[0], -1, NULL) : NULL;
    if (first)
        args[0] = name ? pe_strdup(ctx, name) : 0;
    win_free(name);
    int r = args[1] ? call_name(a, PE_KERNEL32, first ? "FindFirstFileA" : "FindNextFileA", args, 2, v) : 1;
    const uint8_t *g = args[1] ? (const uint8_t *)win_pe_ptr(ctx->img, args[1], 320) : NULL;
    uint8_t *d = (uint8_t *)pe_buf(a, ARG(1), 592);
    if (g && d && (first ? *v != 0xffffffffu : *v)) {
        memset(d, 0, 592);
        memcpy(d, g, 44);
        pe_widen(a, ARG(1) + 44u, (const char *)g + 44, (uint32_t)strlen((const char *)g + 44) + 1u);
        pe_widen(a, ARG(1) + 564u, (const char *)g + 304, (uint32_t)strlen((const char *)g + 304) + 1u);
    }
    if (first && args[0])
        pe_heap_free(ctx, ctx->heap, args[0]);
    if (args[1])
        pe_heap_free(ctx, ctx->heap, args[1]);
    return r;
}

static NOINLINE int kernel(pe_args *a, unsigned fn, uint32_t *eax)
{
    win_pe_ctx *ctx = a->ctx;
    uint32_t v = 0;
    int r = 1;
    switch (fn) {
    case W_RtlMoveMemory: {
        const uint32_t n = ARG(2);
        void *d = n ? pe_buf(a, ARG(0), n) : NULL;
        const void *s = n ? pe_buf(a, ARG(1), n) : NULL;
        if (d && s)
            memmove(d, s, n);
        break;
    }
    case W_RtlFillMemory:
    case W_RtlZeroMemory: {
        const uint32_t n = ARG(1);
        void *d = n ? pe_buf(a, ARG(0), n) : NULL;
        if (d)
            memset(d, fn == W_RtlFillMemory ? (int)(ARG(2) & 0xffu) : 0, n);
        break;
    }

    /* mappings, objects */
    case W_CreateFileMappingA: v = mapping_new(a); break;
    case W_OpenFileMappingA: v = object_open(a, PE_H_MAPPING, ARG(2), 0, 0, 0, NULL); break;
    case W_MapViewOfFile: v = view_map(a); break;
    case W_MapViewOfFileEx:                 /* at an address: not one it can have */
        v = ARG(5) ? failed(a, ERROR_INVALID_ADDRESS) : view_map(a);
        break;
    case W_UnmapViewOfFile:
    case W_FlushViewOfFile: {
        const int i = view_of(ctx, ARG(0));
        if (i < 0) {
            failed(a, ERROR_INVALID_ADDRESS);
        } else if (fn == W_FlushViewOfFile) {
            v = (uint32_t)view_flush(ctx, i);
        } else {
            view_unmap(ctx, i);
            v = 1;
        }
        break;
    }
    case W_OpenEventA: v = object_open(a, PE_H_EVENT, ARG(2), 0, 0, 0, NULL); break;
    case W_OpenMutexA: v = object_open(a, PE_H_MUTEX, ARG(2), 0, 0, 0, NULL); break;
    case W_OpenSemaphoreA: v = object_open(a, PE_H_SEMAPHORE, ARG(2), 0, 0, 0, NULL); break;

    /* processes: the program's own, another task */
    case W_OpenProcess: {
        const uint32_t id = ARG(2);
        if (id == (uint32_t)ctx->task) {
            v = CURRENT_PROCESS;
        } else if (IsTask((HTASK)id) && !(id >> 16)) {
            const int i = pe_new_handle(ctx, PE_H_PROCESS, 0, id);
            v = i < 0 ? failed(a, ERROR_TOO_MANY_OPEN_FILES) : PE_HANDLE(i);
        } else {
            failed(a, ERROR_INVALID_PARAMETER);
        }
        break;
    }
    case W_ReadProcessMemory:
    case W_WriteProcessMemory: {
        const uint32_t n = ARG(3);
        const int write = fn == W_WriteProcessMemory;
        if (ARG(0) != CURRENT_PROCESS) {
            failed(a, ERROR_ACCESS_DENIED);
            break;
        }
        void *there = n ? win_pe_ptr(ctx->img, ARG(1), n) : NULL;
        void *here = n ? pe_buf(a, ARG(2), n) : NULL;
        if (n && (!there || !here)) {
            failed(a, 299);                 /* ERROR_PARTIAL_COPY */
            break;
        }
        if (n)
            memmove(write ? there : here, write ? here : there, n);
        put32(a, ARG(4), n);
        v = 1;
        break;
    }
    case W_VirtualProtectEx: r = forward(a, PE_KERNEL32, "VirtualProtect", 1, &v); break;
    case W_VirtualQueryEx: r = forward(a, PE_KERNEL32, "VirtualQuery", 1, &v); break;
    case W_VirtualLock:
    case W_VirtualUnlock:
    case W_HeapLock:
    case W_HeapUnlock:
    case W_HeapSetInformation:
    case W_FlushInstructionCache:
    case W_SetProcessWorkingSetSize:
    case W_SetThreadAffinityMask:
        v = 1;
        break;
    case W_HeapWalk: failed(a, ERROR_NO_MORE_ITEMS); break;
    case W_InitializeCriticalSectionAndSpinCount:
        r = forward(a, PE_KERNEL32, "InitializeCriticalSection", 0, &v);
        v = 1;
        break;
    case W_TryEnterCriticalSection:
        r = forward(a, PE_KERNEL32, "EnterCriticalSection", 0, &v);
        v = 1;
        break;
    case W_SetCriticalSectionSpinCount: break;
    case W_SleepEx: r = forward(a, PE_KERNEL32, "Sleep", 0, &v); break;
    case W_SwitchToThread:
        if (ctx->yield && ctx->yield()) {
            ctx->stopped = 1;
            r = WINX86_SERVICE_EXIT;
        }
        break;
    case W_WaitForSingleObjectEx: r = forward(a, PE_KERNEL32, "WaitForSingleObject", 0, &v); break;
    case W_WaitForMultipleObjectsEx:
        r = forward(a, PE_KERNEL32, "WaitForMultipleObjects", 0, &v);
        break;
    case W_ExitThread: r = forward(a, PE_KERNEL32, "ExitProcess", 0, &v); break;
    case W_FreeLibraryAndExitThread: r = forward(a, PE_KERNEL32, "ExitProcess", 1, &v); break;
    case W_GetProcessAffinityMask:
        put32(a, ARG(1), 1);
        put32(a, ARG(2), 1);
        v = 1;
        break;
    case W_GetProcessTimes:
    case W_GetThreadTimes: {
        SYSTEMTIME_N t;
        GetLocalTimeN(&t);
        const uint64_t ran = (uint64_t)GetTickCount() * 10000u;
        const uint64_t now = pe_ft_of_dos((uint16_t)((t.wYear - 1980) << 9 | t.wMonth << 5 | t.wDay),
                                          (uint16_t)(t.wHour << 11 | t.wMinute << 5 | t.wSecond / 2));
        put64(a, ARG(1), now - ran);
        put64(a, ARG(2), 0);
        put64(a, ARG(3), 0);
        put64(a, ARG(4), ran);
        v = 1;
        break;
    }
    case W_GetProcessWorkingSetSize:
        put32(a, ARG(1), 0x32000);
        put32(a, ARG(2), 0x159000);
        v = 1;
        break;
    case W_IsProcessorFeaturePresent: break;
    case W_GetSystemPowerStatus: {
        uint8_t *g = (uint8_t *)pe_buf(a, ARG(0), 12);
        if (g) {                            /* the mains, no battery */
            g[0] = 1;
            g[1] = 128;
            g[2] = 255;
            g[3] = 0;
            pe_wr32(g + 4, 0xffffffffu);
            pe_wr32(g + 8, 0xffffffffu);
            v = 1;
        }
        break;
    }

    /* files */
    case W_GetFileInformationByHandle: {
        const uint32_t to = ARG(1), args[4] = { ARG(0), to + 4u, to + 12u, to + 20u };
        const int i = pe_handle_index(ctx, ARG(0), PE_H_FILE);
        uint8_t *g = (uint8_t *)pe_buf(a, to, 52);
        if (i < 0 || !g) {
            failed(a, ERROR_INVALID_HANDLE);
            break;
        }
        memset(g, 0, 52);
        call_name(a, PE_KERNEL32, "GetFileTime", args, 4, &v);
        pe_wr32(g, 0x20);
        pe_wr32(g + 36, file_size(ctx->handle[i].fd));
        pe_wr32(g + 40, 1);
        pe_wr32(g + 48, (uint32_t)i + 1u);
        v = 1;
        break;
    }
    case W_GetCompressedFileSizeA:
    case W_GetFileAttributesExA: {
        const char *name = pe_str(a, ARG(0));
        WINFIND_N e;
        const int there = name && find_one(name, &e);
        const int size = fn == W_GetCompressedFileSizeA;
        if (!there) {
            failed(a, ERROR_FILE_NOT_FOUND);
            v = size ? 0xffffffffu : 0;
        } else if (size) {
            put32(a, ARG(1), 0);
            v = e.size;
        } else {
            uint8_t *g = (uint8_t *)pe_buf(a, ARG(2), 36);
            if (g && !ARG(1)) {
                pe_wr32(g, e.attr & 0x37u ? e.attr & 0x37u : 0x80u);
                times_out(g + 4, &e);
                pe_wr32(g + 28, 0);
                pe_wr32(g + 32, e.size);
                v = 1;
            }
        }
        break;
    }
    case W_GetLongPathNameA: {              /* FAT's names have no longer ones */
        const char *s = pe_str(a, ARG(0));
        WINFIND_N e;
        if (!s || !find_one(s, &e)) {
            failed(a, ERROR_FILE_NOT_FOUND);
            break;
        }
        const uint32_t n = (uint32_t)strlen(s);
        char *d = ARG(2) > n ? (char *)pe_buf(a, ARG(1), n + 1u) : NULL;
        if (d)
            memmove(d, s, n + 1u);
        v = d ? n : n + 1u;
        break;
    }
    case W_GetDiskFreeSpaceExA: {
        const char *s = ARG(0) ? pe_str(a, ARG(0)) : "";
        DWORD some = 0, all = 0;
        const int d = s && s[0] && s[1] == ':' ? (s[0] | 0x20) - 'a' + 1 : 0;
        if (!GetDiskFreeSpaceN(d, &some, &all)) {
            failed(a, ERROR_PATH_NOT_FOUND);
            break;
        }
        put64(a, ARG(1), some);
        put64(a, ARG(2), all);
        put64(a, ARG(3), some);
        v = 1;
        break;
    }
    case W_GetOverlappedResult:             /* done as it was asked for */
        put32(a, ARG(2), get32(a, ARG(1) + 4u));
        v = 1;
        break;
    case W_LockFileEx:
    case W_UnlockFileEx: {
        const int lock = fn == W_LockFileEx;
        const uint32_t ov = ARG(lock ? 5 : 4);
        const uint32_t args[5] = { ARG(0), get32(a, ov + 8u), get32(a, ov + 12u), ARG(lock ? 3 : 2),
                                   ARG(lock ? 4 : 3) };
        r = call_name(a, PE_KERNEL32, lock ? "LockFile" : "UnlockFile", args, 5, &v);
        break;
    }
    case W_FindFirstFileW: r = find_wide(a, 1, &v); break;
    case W_FindNextFileW: r = find_wide(a, 0, &v); break;

    /* resources */
    case W_EnumResourceTypesA:
    case W_EnumResourceTypesW: v = resources(a, 0, fn == W_EnumResourceTypesW); break;
    case W_EnumResourceNamesA:
    case W_EnumResourceNamesW: v = resources(a, 1, fn == W_EnumResourceNamesW); break;
    case W_EnumResourceLanguagesA:
    case W_EnumResourceLanguagesW: v = resources(a, 2, fn == W_EnumResourceLanguagesW); break;

    /* the rest */
    case W_SetLocalTime:
    case W_SetSystemTime: {
        const SYSTEMTIME_N *t = (const SYSTEMTIME_N *)pe_buf(a, ARG(0), 16);
        v = t && SetLocalTimeN(t);
        break;
    }
    case W_Beep:
        MessageBeep((UINT)-1);
        v = 1;
        break;
    case W_GetConsoleCP:
    case W_GetConsoleOutputCP: v = 866; break;
    case W_GetEnvironmentStringsW: {
        const char *e = (const char *)win_pe_ptr(ctx->img, ctx->environment, 1);
        uint32_t n = 0;
        while (e && e[n])
            n += (uint32_t)strlen(e + n) + 1u;
        v = pe_heap_alloc(ctx, ctx->heap, 2u * n + 4u, 1);
        if (v && n)
            pe_widen(a, v, e, n);
        break;
    }
    case W_FreeEnvironmentStringsW: v = (uint32_t)pe_heap_free(ctx, ctx->heap, ARG(0)); break;
    case W_GetStartupInfoW: r = forward(a, PE_KERNEL32, "GetStartupInfoA", 0, &v); break;
    case W_GetVersionExW: {
        uint8_t *d = (uint8_t *)pe_buf(a, ARG(0), 276);
        const uint32_t g = pe_heap_alloc(ctx, ctx->heap, 148, 1);
        const uint8_t *p = g ? (const uint8_t *)win_pe_ptr(ctx->img, g, 148) : NULL;
        if (d && p && pe_rd32(d) >= 276u) {
            put32(a, g, 148);
            call_name(a, PE_KERNEL32, "GetVersionExA", &g, 1, &v);
            memcpy(d + 4, p + 4, 16);
            pe_widen(a, ARG(0) + 20u, (const char *)p + 20, 128);
        }
        if (g)
            pe_heap_free(ctx, ctx->heap, g);
        break;
    }
    default:
        return comm(a, fn, eax);
    }
    *eax = v;
    return r;
}

/* ---------------------------------------------------------------- USER32 */

#define SIF_RANGE           0x01u
#define SIF_PAGE            0x02u
#define SIF_POS             0x04u
#define SIF_DISABLENOSCROLL 0x08u
#define SIF_TRACKPOS        0x10u

/* A scroll bar's page: its thumbs are of one size, but its positions end a
 * page early, as Win32's do. The window has the page and the range the
 * program gave as properties. */
static uint32_t scroll_info(pe_args *a, int set)
{
    static const char *const names[3][2] = {
        { "WINN.HPage", "WINN.HMax" }, { "WINN.VPage", "WINN.VMax" }, { "WINN.Page", "WINN.Max" }
    };
    const HWND h = (HWND)ARG(0);
    const int bar = (int)ARG(1);
    uint8_t *g = (uint8_t *)pe_buf(a, ARG(2), 28);
    if (!g || bar < SB_HORZ || bar > SB_CTL || !IsWindow(h))
        return 0;
    const uint32_t mask = pe_rd32(g + 4);
    const char *const *key = names[bar];
    int lo = 0, hi = 0;
    GetScrollRange(h, bar, &lo, &hi);
    int page = (int)GetPropEx(h, key[0]), max = (int)GetPropEx(h, key[1]);
    if (!page || (max - page + 1 > lo ? max - page + 1 : lo) != hi)
        max = hi;                           /* SetScrollRange's since */
    if (!set) {
        const int pos = GetScrollPos(h, bar);
        if (mask & SIF_RANGE) {
            pe_wr32(g + 8, (uint32_t)lo);
            pe_wr32(g + 12, (uint32_t)max);
        }
        if (mask & SIF_PAGE)
            pe_wr32(g + 16, (uint32_t)page);
        if (mask & SIF_POS)
            pe_wr32(g + 20, (uint32_t)pos);
        if ((mask & SIF_TRACKPOS) && pe_rd32(g) >= 28u)
            pe_wr32(g + 24, (uint32_t)pe_track_pos);
        return 1;
    }
    const BOOL redraw = ARG(3) != 0;
    if (mask & (SIF_RANGE | SIF_PAGE)) {
        if (mask & SIF_RANGE) {
            lo = (int)pe_rd32(g + 8);
            max = (int)pe_rd32(g + 12);
        }
        if (mask & SIF_PAGE) {
            page = (int)pe_rd32(g + 16);
            if (page < 0 || page > max - lo + 1)
                page = max >= lo ? max - lo + 1 : 0;
        }
        const int end = page && max - page + 1 > lo ? max - page + 1 : page ? lo : max;
        if (page) {
            SetPropEx(h, key[0], (DWORD)page);
            SetPropEx(h, key[1], (DWORD)max);
        } else if (GetPropEx(h, key[0])) {
            RemovePropEx(h, key[0]);
            RemovePropEx(h, key[1]);
        }
        if (mask & SIF_DISABLENOSCROLL) {   /* nothing to scroll: shown, but grey */
            EnableScrollBar(h, bar, end > lo ? ESB_ENABLE_BOTH : ESB_DISABLE_BOTH);
            if (end > lo)
                SetScrollRange(h, bar, lo, end, redraw && !(mask & SIF_POS));
        } else {
            SetScrollRange(h, bar, lo, end, redraw && !(mask & SIF_POS));
        }
    }
    if (mask & SIF_POS)
        SetScrollPos(h, bar, (int)pe_rd32(g + 20), redraw);
    return (uint32_t)GetScrollPos(h, bar);
}

#define MIIM_STATE      0x01u
#define MIIM_ID         0x02u
#define MIIM_SUBMENU    0x04u
#define MIIM_CHECKMARKS 0x08u
#define MIIM_TYPE       0x10u
#define MFT_TYPES       (MF_BITMAP | MF_MENUBARBREAK | MF_MENUBREAK | MF_OWNERDRAW | \
                         MF_SEPARATOR | 0x0200u | 0x4000u)
#define MFS_STATES      (MF_GRAYED | MF_DISABLED | MF_CHECKED | MF_HILITE)

/* (menu, item, by position, MENUITEMINFO): Windows 95's, whose size is 44:
 * mask 4, type 8, state 12, id 16, submenu 20, marks 24 and 28, data 32,
 * string 36, its length 40 */
static uint32_t menu_item(pe_args *a, unsigned fn)
{
    const HMENU menu = (HMENU)ARG(0);
    const UINT item = ARG(1);
    const int by_pos = ARG(2) != 0;
    uint8_t *g = (uint8_t *)pe_buf(a, ARG(3), 44);
    if (!g || !IsMenu(menu))
        return 0;
    const UINT mask = pe_rd32(g + 4), type = pe_rd32(g + 8), state = pe_rd32(g + 12);
    const HMENU sub = mask & MIIM_SUBMENU ? (HMENU)pe_rd32(g + 20) : 0;
    const uint32_t s = pe_rd32(g + 36);
    const UINT id = sub ? (UINT)sub : mask & MIIM_ID ? pe_rd32(g + 16) : 0;
    char text[256];
    LPCSTR content = "";
    if (fn != W_GetMenuItemInfoA && (mask & MIIM_TYPE)) {
        if (type & MF_BITMAP)
            content = (LPCSTR)(uintptr_t)(s & 0xffffu);
        else if (type & MF_OWNERDRAW)
            content = (LPCSTR)(uintptr_t)pe_rd32(g + 32);
        else if (!(type & MF_SEPARATOR) && s && (content = pe_str(a, s)) == NULL)
            return 0;
    }
    if (fn == W_InsertMenuItemA) {
        const UINT flags = (by_pos ? MF_BYPOSITION : MF_BYCOMMAND) | (mask & MIIM_TYPE ? type & MFT_TYPES : 0) |
                           (mask & MIIM_STATE ? state & MFS_STATES : 0) | (sub ? MF_POPUP : 0);
        if (!InsertMenu(menu, item, flags, id, content))
            return 0;
        if ((mask & MIIM_STATE) && (state & MFS_DEFAULT))
            SetMenuDefaultItem(menu, id, FALSE);
        if ((mask & MIIM_CHECKMARKS) && !sub)
            SetMenuItemBitmaps(menu, id, MF_BYCOMMAND, (HBITMAP)pe_rd32(g + 28), (HBITMAP)pe_rd32(g + 24));
        return 1;
    }
    int pos = -1, n = GetMenuItemCount(menu);
    if (by_pos)
        pos = (int)item < n ? (int)item : -1;
    for (int i = 0; !by_pos && pos < 0 && i < n; i++)
        if (GetMenuItemID(menu, i) == item)
            pos = i;
    if (pos < 0) {
        /* one of its popups' */
        for (int i = 0; !by_pos && i < n; i++) {
            const HMENU popup = GetSubMenu(menu, i);
            if (popup && GetMenuState(popup, item, MF_BYCOMMAND) != (UINT)-1) {
                const uint32_t args[4] = { (uint32_t)popup, item, 0, ARG(3) };
                uint32_t v;
                call_name(a, PE_USER32, fns[fn].name, args, 4, &v);
                return v;
            }
        }
        return failed(a, 1456);             /* ERROR_MENU_ITEM_NOT_FOUND */
    }
    const UINT st = GetMenuState(menu, (UINT)pos, MF_BYPOSITION);
    const HMENU popup = GetSubMenu(menu, pos);
    const UINT t = popup ? st & 0xffu & ~MF_POPUP : st;     /* its high byte: how many items */
    if (fn == W_GetMenuItemInfoA) {
        if (mask & MIIM_TYPE) {
            const uint32_t cch = pe_rd32(g + 40);
            pe_wr32(g + 8, t & MFT_TYPES & ~MF_POPUP);
            if (!(t & (MF_BITMAP | MF_OWNERDRAW | MF_SEPARATOR))) {
                uint32_t len = (uint32_t)GetMenuString(menu, (UINT)pos, text, sizeof(text), MF_BYPOSITION);
                if (s && cch) {
                    if (len >= cch)
                        len = cch - 1u;
                    char *d = (char *)pe_buf(a, s, len + 1u);
                    if (d) {
                        memcpy(d, text, len);
                        d[len] = 0;
                    }
                }
                pe_wr32(g + 40, len);
            }
        }
        if (mask & MIIM_STATE)
            pe_wr32(g + 12, (t & MFS_STATES) |
                            (GetMenuDefaultItem(menu, TRUE, 0) == (UINT)pos ? MFS_DEFAULT : 0));
        if (mask & MIIM_ID)
            pe_wr32(g + 16, popup ? (uint32_t)popup : GetMenuItemID(menu, pos));
        if (mask & MIIM_SUBMENU)
            pe_wr32(g + 20, (uint32_t)popup);
        if (mask & MIIM_CHECKMARKS) {
            pe_wr32(g + 24, 0);
            pe_wr32(g + 28, 0);
        }
        return 1;
    }
    /* SetMenuItemInfo: what the mask names changed, the rest kept */
    if (mask & (MIIM_TYPE | MIIM_ID | MIIM_SUBMENU)) {
        const UINT nt = mask & MIIM_TYPE ? type & MFT_TYPES : t & MFT_TYPES & ~MF_POPUP;
        const HMENU p = mask & MIIM_SUBMENU ? sub : popup;
        const UINT new_id = p ? (UINT)p : mask & MIIM_ID ? pe_rd32(g + 16) : GetMenuItemID(menu, pos);
        if (!(mask & MIIM_TYPE) && !(nt & (MF_BITMAP | MF_OWNERDRAW | MF_SEPARATOR))) {
            GetMenuString(menu, (UINT)pos, text, sizeof(text), MF_BYPOSITION);
            content = text;
        }
        if (!ModifyMenu(menu, (UINT)pos, MF_BYPOSITION | nt | (t & MFS_STATES) | (p ? MF_POPUP : 0),
                        new_id, content))
            return 0;
    }
    if (mask & MIIM_CHECKMARKS)
        SetMenuItemBitmaps(menu, (UINT)pos, MF_BYPOSITION, (HBITMAP)pe_rd32(g + 28),
                           (HBITMAP)pe_rd32(g + 24));
    if (mask & MIIM_STATE) {
        CheckMenuItem(menu, (UINT)pos, MF_BYPOSITION | (state & MF_CHECKED));
        EnableMenuItem(menu, (UINT)pos, MF_BYPOSITION | (state & (MF_GRAYED | MF_DISABLED)));
        if (state & MFS_DEFAULT)
            SetMenuDefaultItem(menu, (UINT)pos, TRUE);
    }
    return 1;
}

/* the program's procedure a native enumeration calls (one at a time) */
static struct { pe_args *a; uint32_t proc, lp, other; } en;

static BOOL CALLBACK thread_window(HWND h, LPARAM lp)
{
    (void)lp;
    const uint32_t args[2] = { (uint32_t)h, en.lp };
    if ((uint32_t)GetWindowTask(h) != en.other)
        return TRUE;
    return win_pe_call(en.a->ctx, en.proc, args, 2, NULL, 0, NULL) != 0 && going(en.a->ctx);
}

/* a window's property: other: the arguments (EnumPropsEx's 4) */
static BOOL CALLBACK window_prop(HWND h, LPCSTR name, HANDLE data)
{
    win_pe_ctx *ctx = en.a->ctx;
    (void)data;
    const int atom = (uintptr_t)name < 0x10000u;
    if (!atom && (strchr(name, 1) || !strncmp(name, "WINN.", 5)))
        return TRUE;                        /* a high word, WINN's own */
    const uint32_t s = atom ? (uint32_t)(uintptr_t)name : pe_strdup(ctx, name);
    const uint32_t args[4] = { (uint32_t)h, s, GetPropEx(h, name), en.lp };
    const uint32_t r = win_pe_call(ctx, en.proc, args, (int)en.other, NULL, 0, NULL);
    if (!atom && s)
        pe_heap_free(ctx, ctx->heap, s);
    return r != 0 && going(ctx);
}

/* CreateIconIndirect: a DIB as an icon's resource has it (the colours, the
 * mask above them) */
static uint32_t icon_indirect(pe_args *a)
{
    const uint8_t *g = (const uint8_t *)pe_buf(a, ARG(0), 20);
    BITMAP b;
    if (!g)
        return 0;
    const HBITMAP mask = (HBITMAP)pe_rd32(g + 12), color = (HBITMAP)pe_rd32(g + 16);
    if (!GetObject(color ? color : mask, sizeof(b), &b) || b.bmWidth <= 0 || b.bmWidth > 256 ||
        b.bmHeight <= 0 || b.bmHeight > 512)
        return 0;
    const int w = b.bmWidth, h = color ? b.bmHeight : b.bmHeight / 2, bpp = color ? 4 : 1;
    const uint32_t head = 40u + (4u << bpp), mono = (uint32_t)(w + 31) / 32u * 4u;
    const uint32_t bits = (uint32_t)(w * bpp + 31) / 32u * 4u * (uint32_t)h;
    const uint32_t size = head + bits + mono * (uint32_t)h;
    uint8_t *d = (uint8_t *)win_alloc(size + 48u);
    HDC dc = CreateCompatibleDC(0);
    uint32_t v = 0;
    if (d && dc) {
        BITMAPINFO *bi = (BITMAPINFO *)(void *)d;
        memset(d, 0, size + 48u);
        bi->bmiHeader.biSize = 40;
        bi->bmiHeader.biPlanes = 1;
        bi->bmiHeader.biBitCount = (WORD)bpp;
        if (!color) {                       /* both in one: the AND mask, the XOR one below it */
            GetDIBits(dc, mask, 0, (UINT)h * 2u, d + head, bi, DIB_RGB_COLORS);
        } else {
            BITMAPINFO *mi = (BITMAPINFO *)(void *)(d + size);
            GetDIBits(dc, color, 0, (UINT)h, d + head, bi, DIB_RGB_COLORS);
            mi->bmiHeader.biSize = 40;
            mi->bmiHeader.biPlanes = 1;
            mi->bmiHeader.biBitCount = 1;
            GetDIBits(dc, mask, 0, (UINT)h, d + head + bits, mi, DIB_RGB_COLORS);
        }
        bi->bmiHeader.biHeight = 2 * h;
        v = pe_rd32(g) ? (uint32_t)win_icon_from_dib(d, size) :
            (uint32_t)win_cursor_from_dib(d, size, (int)pe_rd32(g + 4), (int)pe_rd32(g + 8));
    }
    if (dc)
        DeleteDC(dc);
    win_free(d);
    return v;
}

/* DrawState(dc, brush, procedure, data, length, x, y, w, h, flags) */
static uint32_t draw_state(pe_args *a)
{
    const HDC dc = (HDC)ARG(0);
    const uint32_t proc = ARG(2), data = ARG(3), flags = ARG(9), type = flags & 15u;
    const int x = (int)ARG(5), y = (int)ARG(6), w = (int)ARG(7), h = (int)ARG(8);
    if (type == DST_COMPLEX || (proc && type != DST_ICON && type != DST_BITMAP)) {
        if (!proc)
            return 0;
        POINT was;
        const uint32_t args[5] = { (uint32_t)dc, data, ARG(4), (uint32_t)w, (uint32_t)h };
        OffsetViewportOrgEx(dc, x, y, &was);
        const uint32_t v = win_pe_call(a->ctx, proc, args, 5, NULL, 0, NULL);
        SetViewportOrgEx(dc, was.x, was.y, NULL);
        return v != 0;
    }
    if (type == DST_TEXT || type == DST_PREFIXTEXT) {
        const int n = ARG(4) ? (int)ARG(4) : -1;
        const char *s = n < 0 ? pe_str(a, data) : (const char *)pe_buf(a, data, (uint32_t)n);
        return s && DrawStateN(dc, 0, type, s, n, 0, x, y, w, h, flags);
    }
    return (uint32_t)DrawStateN(dc, 0, type, NULL, 0, (HANDLE)data, x, y, w, h, flags);
}

/* wsprintfW and wvsprintfW: the arguments at list */
static uint32_t format_wide(pe_args *a, uint32_t list)
{
    enum { SIZE = 1025 };
    char *fmt = pe_narrow_str(a, ARG(1), -1, NULL), *out = (char *)win_alloc(SIZE);
    uint32_t n = 0;
    if (fmt && out) {
        n = pe_format(a, out, SIZE, fmt, list, 1);
        pe_widen(a, ARG(0), out, n + 1u);
    }
    win_free(fmt);
    win_free(out);
    return n;
}

#define HKL_US 0x04090409u
#define HKL_RU 0x04190419u

static uint32_t layout_now(void) { return user_keyboard_layout() ? HKL_RU : HKL_US; }

/* a layout by its language: 1 Russian, 0 US English, -1 WINN has none */
static int layout_of(uint32_t id)
{
    return (id & 0xffffu) == 0x0419u ? 1 : (id & 0xffffu) == 0x0409u ? 0 : -1;
}

static NOINLINE int user(pe_args *a, unsigned fn, uint32_t *eax)
{
    win_pe_ctx *ctx = a->ctx;
    uint32_t v = 0;
    int r = 1;
    switch (fn) {
    case W_GetScrollInfo:
    case W_SetScrollInfo: v = scroll_info(a, fn == W_SetScrollInfo); break;
    case W_GetMenuItemInfoA:
    case W_SetMenuItemInfoA:
    case W_InsertMenuItemA: v = menu_item(a, fn); break;
    case W_TrackPopupMenuEx: {              /* (menu, flags, x, y, window, TPMPARAMS) */
        v = (uint32_t)TrackPopupMenu((HMENU)ARG(0), (UINT)ARG(1), (int)ARG(2), (int)ARG(3), 0,
                                     (HWND)ARG(4), NULL);
        break;
    }
    case W_EnumThreadWindows: {
        const typeof(en) was = en;
        en.a = a;
        en.other = ARG(0);
        en.proc = ARG(1);
        en.lp = ARG(2);
        v = (uint32_t)EnumWindows(thread_window, 0);
        en = was;
        break;
    }
    case W_EnumDesktopWindows: r = forward(a, PE_USER32, "EnumWindows", 1, &v); break;
    case W_EnumPropsA:
    case W_EnumPropsExA: {
        const typeof(en) was = en;
        const int ex = fn == W_EnumPropsExA;
        en.a = a;
        en.proc = ARG(1);
        en.lp = ex ? ARG(2) : 0;
        en.other = ex ? 4 : 3;
        v = (uint32_t)EnumProps((HWND)ARG(0), window_prop);
        en = was;
        break;
    }
    case W_SendMessageCallbackA: {
        r = forward(a, PE_USER32, "SendMessageA", 0, &v);
        if (r == 1 && going(ctx)) {
            const uint32_t args[4] = { ARG(0), ARG(1), ARG(5), v };
            win_pe_call(ctx, ARG(4), args, 4, NULL, 0, NULL);
        }
        v = 1;
        break;
    }
    case W_ShowWindowAsync: r = forward(a, PE_USER32, "ShowWindow", 0, &v); break;
    case W_CreateMDIWindowA: {
        /* (class, title, style, x, y, w, h, client, instance, lParam): WM_MDICREATE's */
        const uint32_t p = pe_heap_alloc(ctx, ctx->heap, 36, 0);
        static const uint8_t from[9] = { 0, 1, 8, 3, 4, 5, 6, 2, 9 };
        if (!p)
            break;
        for (unsigned i = 0; i < 9; i++)
            put32(a, p + 4u * i, ARG(from[i]));
        const uint32_t args[4] = { ARG(7), WM_MDICREATE, 0, p };
        r = call_name(a, PE_USER32, "SendMessageA", args, 4, &v);
        pe_heap_free(ctx, ctx->heap, p);
        break;
    }
    case W_IsWindowUnicode: break;
    case W_GetWindowContextHelpId: v = GetPropEx((HWND)ARG(0), "WINN.Help"); break;
    case W_SetWindowContextHelpId: v = (uint32_t)SetPropEx((HWND)ARG(0), "WINN.Help", ARG(1)); break;
    case W_GetProcessWindowStation: v = 0x0ff1u; break;     /* (there is one of each) */
    case W_GetThreadDesktop: v = 0x0ff2u; break;

    /* the keyboard */
    case W_LoadKeyboardLayoutA: {
        const char *s = pe_str(a, ARG(0));
        uint32_t lang = 0;                  /* its hexadecimal digits */
        for (; s && *s; s++) {
            const int d = *s <= '9' ? *s - '0' : (*s | 0x20) - 'a' + 10;
            if (d < 0 || d > 15)
                break;
            lang = lang << 4 | (uint32_t)d;
        }
        const int k = s ? layout_of(lang) : -1;
        if (k < 0)
            break;
        if (ARG(1) & 1u)                    /* KLF_ACTIVATE */
            user_set_keyboard_layout(k);
        v = k ? HKL_RU : HKL_US;
        break;
    }
    case W_ActivateKeyboardLayout: {
        const uint32_t h = ARG(0);          /* HKL_NEXT (1), HKL_PREV (0): the other one */
        const int k = h <= 1u ? !user_keyboard_layout() : layout_of(h);
        v = k < 0 ? 0 : layout_now();
        if (k >= 0)
            user_set_keyboard_layout(k);
        break;
    }
    case W_GetKeyboardLayoutList: {
        const int n = (int)ARG(0);
        if (n > 0)
            put32(a, ARG(1), HKL_US);
        if (n > 1)
            put32(a, ARG(1) + 4u, HKL_RU);
        v = n == 1 ? 1 : 2;
        break;
    }
    case W_UnloadKeyboardLayout: v = 1; break;
    case W_ToAsciiEx: r = forward(a, PE_USER32, "ToAscii", 0, &v); break;
    case W_MapVirtualKeyExA: r = forward(a, PE_USER32, "MapVirtualKeyA", 0, &v); break;
    case W_VkKeyScanExA: r = forward(a, PE_USER32, "VkKeyScanA", 0, &v); break;

    /* the display: the mode it is in */
    case W_EnumDisplaySettingsA:
    case W_ChangeDisplaySettingsA: {
        const int change = fn == W_ChangeDisplaySettingsA;
        const uint32_t at = ARG(change ? 0 : 2);
        uint8_t *g = at ? (uint8_t *)pe_buf(a, at, 124) : NULL;
        HDC dc = GetDC(0);
        const uint32_t now[3] = { (uint32_t)(GetDeviceCaps(dc, BITSPIXEL) * GetDeviceCaps(dc, PLANES)),
                                  (uint32_t)GetSystemMetrics(SM_CXSCREEN),
                                  (uint32_t)GetSystemMetrics(SM_CYSCREEN) };
        ReleaseDC(0, dc);
        if (change) {                       /* DISP_CHANGE_SUCCESSFUL, _BADMODE */
            const uint32_t f = g ? pe_rd32(g + 40) : 0;
            for (int i = 0; i < 3; i++)
                if ((f & (0x40000u << i)) && pe_rd32(g + 104 + 4 * i) != now[i])
                    v = 0xfffffffeu;
            break;
        }
        if (!g || (ARG(1) && ARG(1) < 0xfffffffeu))
            break;
        memset(g + 40, 0, 84);
        pe_wr32(g + 40, 0x5c0000u);         /* DM_BITSPERPEL, _PELSWIDTH, _PELSHEIGHT, _FREQUENCY */
        for (int i = 0; i < 3; i++)
            pe_wr32(g + 104 + 4 * i, now[i]);
        pe_wr32(g + 120, 60);
        v = 1;
        break;
    }

    /* pictures */
    case W_CreateIconIndirect: v = icon_indirect(a); break;
    case W_DrawStateA: {
        void *dib = win_pe_dib_begin(ctx, (HDC)ARG(0));
        v = draw_state(a);
        win_pe_dib_end(ctx, dib);
        break;
    }
    case W_DrawCaption: {                   /* (window, dc, RECT, flags) */
        const HWND h = (HWND)ARG(0);
        const HDC dc = (HDC)ARG(1);
        const RECT *rc = (const RECT *)pe_buf(a, ARG(2), sizeof(RECT));
        const uint32_t f = ARG(3);          /* DC_ACTIVE 1, DC_TEXT 8 */
        char s[128];
        if (!rc)
            break;
        void *dib = win_pe_dib_begin(ctx, dc);
        RECT to = *rc;
        const COLORREF was = SetTextColor(dc, GetSysColor(f & 1u ? COLOR_CAPTIONTEXT : COLOR_INACTIVECAPTIONTEXT));
        const int mode = SetBkMode(dc, TRANSPARENT);
        HBRUSH b = CreateSolidBrush(GetSysColor(f & 1u ? COLOR_ACTIVECAPTION : COLOR_INACTIVECAPTION));
        FillRect(dc, &to, b);
        DeleteObject(b);
        if (f & 8u)
            DrawText(dc, s, GetWindowText(h, s, sizeof(s)), &to,
                     DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
        SetBkMode(dc, mode);
        SetTextColor(dc, was);
        win_pe_dib_end(ctx, dib);
        v = 1;
        break;
    }

    /* text */
    case W_LoadStringW: {                   /* (instance, number, buffer, characters) */
        const int m = pe_module_of_instance(ctx, ARG(0));
        const uint32_t id = ARG(1);
        uint32_t data, size, n = ARG(3);
        if (m < 0 || (int32_t)n <= 0 || !win_pe_resource(ctx->img, m, (const char *)(uintptr_t)6u,
                                                         (const char *)(uintptr_t)((id >> 4) + 1u), &data, &size))
            break;
        const uint8_t *s = (const uint8_t *)win_pe_ptr(ctx->img, data, size);
        uint32_t at = 0;
        for (unsigned i = 0; s && i < (id & 15u) && at + 2u <= size; i++)
            at += 2u + 2u * pe_rd16(s + at);
        if (!s || at + 2u > size)
            break;
        uint32_t len = pe_rd16(s + at);
        if (at + 2u + 2u * len > size)
            break;
        if (len > n - 1u)
            len = n - 1u;
        uint8_t *d = (uint8_t *)pe_buf(a, ARG(2), 2u * len + 2u);
        if (d) {
            memcpy(d, s + at + 2, 2u * len);
            pe_wr16(d + 2u * len, 0);
            v = len;
        }
        break;
    }
    case W_wsprintfW: v = format_wide(a, a->esp + 12u); break;
    case W_wvsprintfW: v = format_wide(a, ARG(2)); break;
    case W_MessageBoxExA: r = forward(a, PE_USER32, "MessageBoxA", 0, &v); break;
    default:
        return 0;
    }
    *eax = v;
    return r;
}

/* ---------------------------------------------------------------- GDI32 */

/* EnumMetaFile: the objects' table and a record in the program's heap */
static int meta_record(void *x, HDC h, HGDIOBJ *table, int n, const uint8_t *rec, uint32_t bytes)
{
    pe_args *a = (pe_args *)x;
    win_pe_ctx *ctx = a->ctx;
    const uint32_t t = pe_heap_alloc(ctx, ctx->heap, 4u * (uint32_t)n + 4u + bytes, 0);
    const uint32_t at = t + 4u * (uint32_t)n + 4u;
    if (!t)
        return 0;
    for (int i = 0; i < n; i++)
        put32(a, t + 4u * (uint32_t)i, table[i]);
    memcpy(win_pe_ptr(ctx->img, at, bytes), rec, bytes);
    const uint32_t args[5] = { (uint32_t)h, t, at, (uint32_t)n, ARG(3) };
    const uint32_t r = win_pe_call(ctx, ARG(2), args, 5, NULL, 0, NULL);
    for (int i = 0; i < n; i++)             /* PlayMetaFileRecord made some */
        table[i] = (HGDIOBJ)get32(a, t + 4u * (uint32_t)i);
    pe_heap_free(ctx, ctx->heap, t);
    return r != 0 && going(ctx);
}

static int CALLBACK object_of_dc(void *obj, LPARAM lp)
{
    win_pe_ctx *ctx = en.a->ctx;
    const uint32_t n = en.other == OBJ_PEN ? sizeof(LOGPEN) : sizeof(LOGBRUSH);
    const uint32_t p = pe_heap_alloc(ctx, ctx->heap, n, 0);
    (void)lp;
    if (!p)
        return 0;
    memcpy(win_pe_ptr(ctx->img, p, n), obj, n);
    const uint32_t args[2] = { p, en.lp };
    const uint32_t r = win_pe_call(ctx, en.proc, args, 2, NULL, 0, NULL);
    pe_heap_free(ctx, ctx->heap, p);
    return r != 0 && going(ctx);
}

/* EnumFontFamiliesEx: ENUMLOGFONTEX (188 bytes), NEWTEXTMETRICEX (96); other:
 * the character set wanted */
static int CALLBACK font_of_dc(const LOGFONT *lf, const TEXTMETRIC *tm, int type, LPARAM lp)
{
    uint8_t b[288];
    (void)lp;
    if (en.other != DEFAULT_CHARSET && en.other != lf->lfCharSet)
        return 1;
    memset(b, 0, sizeof(b));
    memcpy(b, lf, 60);
    memcpy(b + 60, lf->lfFaceName, LF_FACESIZE);
    memcpy(b + 124, lf->lfWeight >= FW_BOLD ? "Bold" : "Regular", 8);
    memcpy(b + 156, lf->lfCharSet == SYMBOL_CHARSET ? "Symbol" : "Cyrillic", 9);
    pe_textmetric(tm, b + 188);
    const uint32_t at = win_pe_blob(en.a->ctx, sizeof(b));
    if (!at)
        return 0;
    const uint32_t args[4] = { at, at + 188u, (uint32_t)type, en.lp };
    return win_pe_call(en.a->ctx, en.proc, args, 4, b, sizeof(b), NULL) != 0 && going(en.a->ctx);
}

/* a LOGFONTW (92 bytes) and a LOGFONT: the numbers are the same 28 */
static void logfont_out(uint8_t *g, const LOGFONT *lf)
{
    memset(g, 0, 92);
    memcpy(g, lf, 28);
    for (int i = 0; i < LF_FACESIZE && lf->lfFaceName[i]; i++)
        pe_wr16(g + 28 + 2 * i, win_ansi_unicode((uint8_t)lf->lfFaceName[i]));
}

/* the widths of a range of Unicode characters: GetCharWidthW (abc 0), the
 * ABC ones; as floats */
static uint32_t widths(pe_args *a, int abc, int wide, int floats)
{
    const HDC dc = (HDC)ARG(0);
    const uint32_t first = ARG(1), last = ARG(2), n = last - first + 1u, each = abc ? 12 : 4;
    uint8_t *g = last >= first && n <= 0x10000u ? (uint8_t *)pe_buf(a, ARG(3), n * each) : NULL;
    if (!g)
        return 0;
    for (uint32_t i = 0; i < n; i++, g += each) {
        const UINT c = wide ? (uint8_t)pe_narrow((uint16_t)(first + i)) : first + i;
        int w[3] = { 0, 0, 0 };
        ABC t;
        if (!abc) {
            if (!GetCharWidth(dc, c, c, w))
                return 0;
        } else if (GetCharABCWidths(dc, c, c, &t)) {
            w[0] = t.abcA;
            w[1] = (int)t.abcB;
            w[2] = t.abcC;
        } else if (!floats || !GetCharWidth(dc, c, c, w + 1)) {
            return 0;
        }
        for (unsigned k = 0; k < each / 4u; k++) {
            if (floats) {
                const float f = (float)w[k];
                memcpy(g + 4 * k, &f, 4);
            } else {
                pe_wr32(g + 4 * k, (uint32_t)w[k]);
            }
        }
    }
    return 1;
}

static NOINLINE int gdi(pe_args *a, unsigned fn, uint32_t *eax)
{
    win_pe_ctx *ctx = a->ctx;
    uint32_t v = 0;
    int r = 1;
    switch (fn) {
    case W_CreateDIBPatternBrush: {         /* a block's packed DIB */
        uint32_t args[2] = { ARG(0), ARG(1) }, block = args[0];
        r = call_name(a, PE_KERNEL32, "GlobalLock", &block, 1, &args[0]);
        if (r != 1 || !args[0])
            break;
        r = call_name(a, PE_GDI32, "CreateDIBPatternBrushPt", args, 2, &v);
        call_name(a, PE_KERNEL32, "GlobalUnlock", &block, 1, &args[0]);
        break;
    }
    case W_CancelDC:
    case W_GdiFlush:
    case W_GdiGetBatchLimit:
    case W_GdiSetBatchLimit:
    case W_GetGraphicsMode:                 /* GM_COMPATIBLE */
        v = 1;
        break;
    case W_SetGraphicsMode: v = ARG(1) == 1u ? 1 : failed(a, ERROR_CALL_NOT_IMPLEMENTED); break;
    case W_GetWorldTransform: {             /* 1, 0, 0, 1, 0, 0 */
        uint8_t *g = (uint8_t *)pe_buf(a, ARG(1), 24);
        if (g) {
            memset(g, 0, 24);
            pe_wr32(g, 0x3f800000u);
            pe_wr32(g + 12, 0x3f800000u);
            v = 1;
        }
        break;
    }
    case W_GetObjectType: {
        const wdc *dc;
        v = ARG(0) >> 16 ? 0 : (uint32_t)IsGDIObject((HGDIOBJ)ARG(0));
        if (v == OBJ_DC && (dc = gdi_dc((HDC)ARG(0))) != NULL)
            v = dc->meta ? OBJ_METADC : dc->bitmap && !dc->prn ? 10 /* OBJ_MEMDC */ : OBJ_DC;
        if (!v)
            failed(a, ERROR_INVALID_HANDLE);
        break;
    }
    case W_GetCurrentObject: {
        const wdc *dc = gdi_dc((HDC)ARG(0));
        if (!dc)
            break;
        switch (ARG(1)) {
        case OBJ_PEN: v = dc->pen; break;
        case OBJ_BRUSH: v = dc->brush; break;
        case OBJ_PAL: v = dc->pal; break;
        case OBJ_FONT: v = dc->font; break;
        case OBJ_BITMAP: v = dc->bitmap; break;
        default: break;
        }
        break;
    }
    case W_EnumObjects: {
        const typeof(en) was = en;
        en.a = a;
        en.other = ARG(1);
        en.proc = ARG(2);
        en.lp = ARG(3);
        if (en.other == OBJ_PEN || en.other == OBJ_BRUSH)
            v = (uint32_t)EnumObjects((HDC)ARG(0), (int)en.other, object_of_dc, 0);
        en = was;
        break;
    }

    /* metafiles */
    case W_EnumMetaFile: v = (uint32_t)mf_enum((HDC)ARG(0), (HMETAFILE)ARG(1), meta_record, a); break;
    case W_PlayMetaFileRecord: {            /* (dc, table, record, objects) */
        const uint32_t n = ARG(3);
        const uint8_t *rec = (const uint8_t *)pe_buf(a, ARG(2), 6);
        const uint32_t bytes = rec ? 2u * pe_rd32(rec) : 0;
        rec = bytes >= 6u ? (const uint8_t *)pe_buf(a, ARG(2), bytes) : NULL;
        HGDIOBJ *t = rec && n < 0x4000u ? (HGDIOBJ *)win_alloc(sizeof(HGDIOBJ) * (n + 1u)) : NULL;
        if (!t)
            break;
        for (uint32_t i = 0; i < n; i++)
            t[i] = (HGDIOBJ)get32(a, ARG(1) + 4u * i);
        void *dib = win_pe_dib_begin(ctx, (HDC)ARG(0));
        mf_play_record((HDC)ARG(0), t, (int)n, rec, bytes);
        win_pe_dib_end(ctx, dib);
        for (uint32_t i = 0; i < n; i++)
            put32(a, ARG(1) + 4u * i, t[i]);
        win_free(t);
        v = 1;
        break;
    }
    case W_GetMetaFileBitsEx: {             /* (metafile, size, buffer) */
        uint32_t n = 0;
        const uint8_t *p = mf_bits((HMETAFILE)ARG(0), &n);
        if (p && ARG(2)) {
            if (n > ARG(1))
                n = ARG(1);
            uint8_t *d = n ? (uint8_t *)pe_buf(a, ARG(2), n) : NULL;
            if (d)
                memcpy(d, p, n);
        }
        v = p ? n : failed(a, ERROR_INVALID_HANDLE);
        break;
    }
    case W_SetMetaFileBitsEx: {             /* (size, bits) */
        const uint8_t *p = ARG(0) >= 18u ? (const uint8_t *)pe_buf(a, ARG(1), ARG(0)) : NULL;
        v = p ? (uint32_t)mf_from_bits(p, ARG(0)) : 0;
        if (!v)
            failed(a, 13);                  /* ERROR_INVALID_DATA */
        break;
    }

    /* fonts */
    case W_GetOutlineTextMetricsA: {        /* (dc, size, buffer): the native one's layout
                                             * but for the TEXTMETRIC in it */
        _Static_assert(sizeof(OUTLINETEXTMETRIC) == 212, "Win32's size");
        const uint32_t n = ARG(2) ? ARG(1) : 0;
        uint8_t *g = n >= 212u ? (uint8_t *)pe_buf(a, ARG(2), n) : NULL;
        if (n && !g)
            break;
        v = GetOutlineTextMetrics((HDC)ARG(0), n, (LPOUTLINETEXTMETRIC)(void *)g);
        if (v && g) {
            const TEXTMETRIC t = ((const OUTLINETEXTMETRIC *)(const void *)g)->otmTextMetrics;
            pe_textmetric(&t, g + 4);
        }
        break;
    }
    case W_EnumFontFamiliesExA: {           /* (dc, LOGFONT, procedure, lParam, flags) */
        const LOGFONT *lf = (const LOGFONT *)pe_buf(a, ARG(1), sizeof(LOGFONT));
        const typeof(en) was = en;
        char face[LF_FACESIZE];
        if (!lf || !ARG(2))
            break;
        lstrcpyn(face, lf->lfFaceName, sizeof(face));
        en.a = a;
        en.other = lf->lfCharSet;
        en.proc = ARG(2);
        en.lp = ARG(3);
        v = (uint32_t)EnumFontFamilies((HDC)ARG(0), face[0] ? face : NULL, font_of_dc, 0);
        en = was;
        break;
    }
    case W_GetTextCharsetInfo: {            /* (dc, FONTSIGNATURE, flags): the character set */
        TEXTMETRIC tm;
        uint8_t *g = ARG(1) ? (uint8_t *)pe_buf(a, ARG(1), 24) : NULL;
        v = GetTextMetrics((HDC)ARG(0), &tm) && tm.tmCharSet == SYMBOL_CHARSET ? SYMBOL_CHARSET : 204;
        if (g) {
            memset(g, 0, 24);
            pe_wr32(g + 16, v == 204u ? 4u : 0x80000000u);  /* code page 1251's bit */
        }
        break;
    }
    case W_TranslateCharsetInfo: {          /* (what, CHARSETINFO, TCI_SRCCHARSET 1, _CODEPAGE 2,
                                             * _FONTSIG 3) */
        static const struct { uint8_t set; uint16_t cp; uint32_t bit; } sets[] = {
            { 204, 1251, 4 }, { 0, 1252, 1 }, { 238, 1250, 2 }, { 255, 866, 0x40000000u },
            { SYMBOL_CHARSET, 42, 0x80000000u },
        };
        const uint32_t how = ARG(2);
        const uint32_t what = how == 3u ? get32(a, ARG(0) + 16u) : ARG(0);
        uint8_t *g = (uint8_t *)pe_buf(a, ARG(1), 32);
        for (unsigned i = 0; g && !v && i < sizeof(sets) / sizeof(sets[0]); i++)
            if (how == 1u ? sets[i].set == what : how == 2u ? sets[i].cp == what :
                how == 3u && (sets[i].bit & what)) {
                memset(g, 0, 32);
                pe_wr32(g, sets[i].set);
                pe_wr32(g + 4, sets[i].cp);
                pe_wr32(g + 24, sets[i].bit);
                v = 1;
            }
        break;
    }
    case W_GetCharWidthW:
    case W_GetCharWidth32W: v = widths(a, 0, 1, 0); break;
    case W_GetCharABCWidthsW: v = widths(a, 1, 1, 0); break;
    case W_GetCharWidthFloatA: v = widths(a, 0, 0, 1); break;
    case W_GetCharABCWidthsFloatA: v = widths(a, 1, 0, 1); break;
    case W_CreateFontIndirectW: {
        const uint8_t *g = (const uint8_t *)pe_buf(a, ARG(0), 92);
        LOGFONT lf;
        if (!g)
            break;
        memset(&lf, 0, sizeof(lf));
        memcpy(&lf, g, 28);
        for (int i = 0; i < LF_FACESIZE - 1 && pe_rd16(g + 28 + 2 * i); i++)
            lf.lfFaceName[i] = pe_narrow(pe_rd16(g + 28 + 2 * i));
        v = (uint32_t)CreateFontIndirect(&lf);
        break;
    }
    case W_GetTextMetricsW: {               /* the four characters are Unicode */
        uint8_t *g = (uint8_t *)pe_buf(a, ARG(1), 60), b[56];
        TEXTMETRIC tm;
        if (!g || !GetTextMetrics((HDC)ARG(0), &tm))
            break;
        pe_textmetric(&tm, b);
        memset(g, 0, 60);
        memcpy(g, b, 44);
        for (int i = 0; i < 4; i++)
            pe_wr16(g + 44 + 2 * i, win_ansi_unicode(b[44 + i]));
        memcpy(g + 52, b + 48, 5);
        v = 1;
        break;
    }
    case W_GetObjectW: {                    /* a font's name is Unicode; the rest as it is */
        LOGFONT lf;
        uint8_t b[92];
        if (ARG(0) >> 16 || IsGDIObject((HGDIOBJ)ARG(0)) != OBJ_FONT) {
            r = forward(a, PE_GDI32, "GetObjectA", 0, &v);
            break;
        }
        if (!GetObject((HGDIOBJ)ARG(0), sizeof(lf), &lf))
            break;
        logfont_out(b, &lf);
        v = !ARG(2) || ARG(1) > 92u ? 92u : ARG(1);
        uint8_t *g = ARG(2) && v ? (uint8_t *)pe_buf(a, ARG(2), v) : NULL;
        if (g)
            memcpy(g, b, v);
        break;
    }

    /* drawing */
    case W_ExtCreatePen: {                  /* (style, width, LOGBRUSH, dashes, their lengths) */
        const uint8_t *g = (const uint8_t *)pe_buf(a, ARG(2), 12);
        const uint32_t style = ARG(0) & 15u;
        if (g)
            v = (uint32_t)CreatePen(style > 6u ? PS_SOLID : (int)style, (int)ARG(1), pe_rd32(g + 4));
        break;
    }
    case W_GetRegionData: {                 /* (region, size, RGNDATA) */
        const wrgn *g = gdi_region((HRGN)ARG(0));
        const uint32_t need = g ? 32u + 16u * (uint32_t)g->n : 0;
        if (!ARG(2) || !g || ARG(1) < need) {
            v = ARG(2) && g ? 0 : need;
            break;
        }
        uint8_t *d = (uint8_t *)pe_buf(a, ARG(2), need);
        if (!d)
            break;
        pe_wr32(d, 32);
        pe_wr32(d + 4, 1);                  /* RDH_RECTANGLES */
        pe_wr32(d + 8, (uint32_t)g->n);
        pe_wr32(d + 12, 16u * (uint32_t)g->n);
        memcpy(d + 16, &g->box, 16);
        if (g->n)
            memcpy(d + 32, g->r, 16u * (uint32_t)g->n);
        v = need;
        break;
    }
    case W_PolylineTo: {
        const HDC dc = (HDC)ARG(0);
        const uint32_t n = ARG(2);
        const POINT *p = n && n < 0x10000u ? (const POINT *)pe_buf(a, ARG(1), 8u * n) : NULL;
        if (!p)
            break;
        void *dib = win_pe_dib_begin(ctx, dc);
        for (uint32_t i = 0; i < n; i++)
            LineTo(dc, p[i].x, p[i].y);
        win_pe_dib_end(ctx, dib);
        v = 1;
        break;
    }
    case W_PolyTextOutA:                    /* (dc, POLYTEXTs, count) */
        for (uint32_t i = 0, at = ARG(1); r == 1 && i < ARG(2) && !a->bad; i++, at += 40) {
            const uint32_t args[8] = { ARG(0), get32(a, at), get32(a, at + 4u), get32(a, at + 16u),
                                       at + 20u, get32(a, at + 12u), get32(a, at + 8u), get32(a, at + 36u) };
            r = call_name(a, PE_GDI32, "ExtTextOutA", args, 8, &v);
        }
        break;
    case W_StartDocW: {
        const uint8_t *g = (const uint8_t *)pe_buf(a, ARG(1), 12);
        char *name = g ? pe_narrow_str(a, pe_rd32(g + 4), -1, NULL) : NULL;
        char *to = g ? pe_narrow_str(a, pe_rd32(g + 8), -1, NULL) : NULL;
        DOCINFO di;
        di.cbSize = sizeof(di);
        di.lpszDocName = name;
        di.lpszOutput = to;
        v = g && !a->bad ? (uint32_t)StartDoc((HDC)ARG(0), &di) : 0xffffffffu;
        win_free(name);
        win_free(to);
        break;
    }
    default:
        return 0;
    }
    *eax = v;
    return r;
}

/* ---------------------------------------------------------------- WINSPOOL */

/* the i-th printer of WIN.INI ("name=DRIVER,PORT"): its line in buf */
static int printer_at(int i, char *buf, size_t cap, const char **name, const char **driver,
                      const char **port)
{
    int n = GetPrintersN(buf, (int)cap, NULL, 0);
    char *p = buf;
    if (i >= n)
        return 0;
    while (i--)
        p += strlen(p) + 1;
    char *e = strchr(p, '='), *c = e ? strchr(e, ',') : NULL;
    if (!c)
        return 0;
    *e = *c = 0;
    *name = p;
    *driver = e + 1;
    *port = c + 1;
    return 1;
}

/* the one of a name (NULL: the default one): its place, -1 none */
static int printer_named(const char *want, char *buf, size_t cap, const char **name,
                         const char **driver, const char **port)
{
    char def[128];
    if (!want || !*want) {
        GetProfileString("windows", "device", "", def, sizeof(def));
        char *c = strchr(def, ',');
        if (c)
            *c = 0;
        want = def;
    }
    for (int i = 0; printer_at(i, buf, cap, name, driver, port); i++)
        if (!lstrcmpi(*name, want))
            return i;
    return -1;
}

/* a string at the end of a buffer (*end goes down), its address in a field */
static void tail(pe_args *a, uint32_t field, uint32_t *end, const char *s)
{
    const uint32_t n = (uint32_t)strlen(s) + 1u;
    *end -= n;
    char *d = (char *)pe_buf(a, *end, n);
    if (d)
        memcpy(d, s, n);
    put32(a, field, *end);
}

/* PRINTER_INFO_1, _2, _4 and _5 of a printer at at, its strings below end;
 * the bytes it takes (at 0: only them) */
static uint32_t printer_info(pe_args *a, uint32_t level, uint32_t at, uint32_t *end,
                             const char *name, const char *driver, const char *port)
{
    char desc[200];
    const uint32_t n = (uint32_t)strlen(name) + 1u, d = (uint32_t)strlen(driver) + 1u,
                   p = (uint32_t)strlen(port) + 1u;
    const uint32_t size = level == 1u ? 16u : level == 2u ? 84u : level == 4u ? 12u : 20u;
    pe_fmt(desc, sizeof(desc), "%s,%s,%s", name, driver, port);
    if (!at)
        return size + (level == 1u ? 2u * n + d + p + 1u : level == 2u ? n + d + p + 9u + 4u :
                       level == 4u ? n : n + p);
    memset(pe_buf(a, at, size), 0, size);
    switch (level) {
    case 1:
        put32(a, at, 0x00800000u);          /* PRINTER_ENUM_ICON8 */
        tail(a, at + 4u, end, desc);
        tail(a, at + 8u, end, name);
        tail(a, at + 12u, end, "");
        break;
    case 2:
        tail(a, at + 4u, end, name);
        tail(a, at + 12u, end, port);
        tail(a, at + 16u, end, driver);
        tail(a, at + 20u, end, "");
        put32(a, at + 8u, get32(a, at + 20u));
        put32(a, at + 24u, get32(a, at + 20u));
        tail(a, at + 32u, end, "WinPrint");
        put32(a, at + 36u, get32(a, at + 20u));
        put32(a, at + 40u, get32(a, at + 20u));
        put32(a, at + 52u, 0x40);           /* PRINTER_ATTRIBUTE_LOCAL */
        break;
    case 4:
        tail(a, at, end, name);
        put32(a, at + 8u, 0x40);
        break;
    default:
        tail(a, at, end, name);
        tail(a, at + 4u, end, port);
        put32(a, at + 8u, 0x40);
        put32(a, at + 12u, 15000);
        put32(a, at + 16u, 45000);
        break;
    }
    return size;
}

static NOINLINE int spool(pe_args *a, unsigned fn, uint32_t *eax)
{
    win_pe_ctx *ctx = a->ctx;
    char *buf = (char *)win_alloc(2048);
    const char *name = "", *driver = "", *port = "";
    uint32_t v = 0;
    if (!buf)
        return 1;
    /* a printer's handle: its place in WIN.INI */
    const uint32_t h = fn == W_DocumentPropertiesA ? ARG(1) : ARG(0);
    const int i = pe_handle_index(ctx, h, PE_H_PRINTER);
    switch (fn) {
    case W_OpenPrinterA: {                  /* (name, HANDLE *, defaults) */
        const char *s = ARG(0) ? pe_str(a, ARG(0)) : NULL;
        const int p = printer_named(s, buf, 2048, &name, &driver, &port);
        const int k = p < 0 ? -1 : pe_new_handle(ctx, PE_H_PRINTER, p, 0);
        if (k < 0) {
            failed(a, 1801);                /* ERROR_INVALID_PRINTER_NAME */
            break;
        }
        put32(a, ARG(1), PE_HANDLE(k));
        v = 1;
        break;
    }
    case W_ClosePrinter:
        if (i < 0) {
            failed(a, ERROR_INVALID_HANDLE);
            break;
        }
        ctx->handle[i].kind = PE_H_FREE;
        v = 1;
        break;
    case W_DocumentPropertiesA: {           /* (window, printer, device, out, in, mode) */
        const char *s = ARG(2) ? pe_str(a, ARG(2)) : NULL;
        const uint32_t mode = ARG(5);
        v = 0xffffffffu;
        if (i >= 0 ? !printer_at(ctx->handle[i].fd, buf, 2048, &name, &driver, &port)
                   : printer_named(s, buf, 2048, &name, &driver, &port) < 0)
            break;
        DEVMODE *out = (mode & DM_COPY) && ARG(3) ? (DEVMODE *)pe_buf(a, ARG(3), sizeof(DEVMODE)) : NULL;
        const DEVMODE *in = (mode & DM_MODIFY) && ARG(4) ?
                            (const DEVMODE *)pe_buf(a, ARG(4), sizeof(DEVMODE)) : NULL;
        DEVMODE m;
        if (in)
            m = *in;                        /* (it may be the same) */
        v = (uint32_t)PrinterDeviceModeN((HWND)ARG(0), driver, out, name, port, in ? &m : NULL, NULL,
                                         mode & (in ? ~0u : ~(uint32_t)DM_MODIFY));
        break;
    }
    case W_DeviceCapabilitiesA: {           /* (device, port, what, out, DEVMODE) */
        const char *s = pe_str(a, ARG(0));
        const DEVMODE *in = ARG(4) ? (const DEVMODE *)pe_buf(a, ARG(4), sizeof(DEVMODE)) : NULL;
        char *out = ARG(3) ? (char *)pe_buf(a, ARG(3), 2) : NULL;
        v = !s || a->bad || printer_named(s, buf, 2048, &name, &driver, &port) < 0 ? 0xffffffffu :
            PrinterCapabilitiesN(driver, name, port, ARG(2), out, in);
        break;
    }
    case W_GetPrinterA:                     /* (printer, level, buffer, size, needed) */
    case W_EnumPrintersA: {                 /* (flags, name, level, buffer, size, needed, how many) */
        const int all = fn == W_EnumPrintersA;
        const uint32_t level = ARG(all ? 2 : 1), out = ARG(all ? 3 : 2), size = ARG(all ? 4 : 3);
        uint32_t need = 0, n = 0;
        if (level != 1u && level != 2u && level != 4u && level != 5u) {
            failed(a, 124);                 /* ERROR_INVALID_LEVEL */
            break;
        }
        const int from = all ? 0 : i < 0 ? 0x7fff : ctx->handle[i].fd;
        for (int k = from; (all || k == from) && printer_at(k, buf, 2048, &name, &driver, &port); k++)
            need += printer_info(a, level, 0, NULL, name, driver, port);
        put32(a, ARG(all ? 5 : 4), need);
        if (all)
            put32(a, ARG(6), 0);
        if (need > size || (need && !pe_buf(a, out, need))) {
            failed(a, ERROR_INSUFFICIENT_BUFFER);
            break;
        }
        if (!all && !need) {
            failed(a, ERROR_INVALID_HANDLE);
            break;
        }
        uint32_t at = out, end = out + need;
        for (int k = from; (all || k == from) && printer_at(k, buf, 2048, &name, &driver, &port); k++, n++)
            at += printer_info(a, level, at, &end, name, driver, port);
        if (all)
            put32(a, ARG(6), n);
        v = 1;
        break;
    }
    }
    win_free(buf);
    *eax = v;
    return 1;
}

/* ---------------------------------------------------------------- the registry's Unicode values */

static int is_text(uint32_t type) { return type == 1u || type == 2u || type == 7u; }

/* a value's data (n bytes at s, the ANSI ones) as the caller gets it: at to,
 * *cb its room, what it needs */
static uint32_t value_out(pe_args *a, uint32_t type, const uint8_t *s, uint32_t n, uint32_t to,
                          uint32_t cb)
{
    const uint32_t need = is_text(type) ? 2u * n : n, room = cb ? get32(a, cb) : 0;
    put32(a, cb, need);
    if (!to)
        return 0;
    if (room < need)
        return ERROR_MORE_DATA;
    uint8_t *d = need ? (uint8_t *)pe_buf(a, to, need) : NULL;
    if (d && is_text(type))
        pe_widen(a, to, (const char *)s, n);
    else if (d)
        memcpy(d, s, n);
    return 0;
}

static NOINLINE int registry(pe_args *a, unsigned fn, uint32_t *eax)
{
    win_pe_ctx *ctx = a->ctx;
    const int set = fn == W_RegSetValueExW, all = fn == W_RegEnumValueW;
    enum { SIZE = 0x4000, NAME = 256 };
    /* its name, then its type, its lengths, then its data */
    const uint32_t f = pe_heap_alloc(ctx, ctx->heap, NAME + 16u + SIZE, 1);
    const uint32_t type_at = f + NAME, cch_at = type_at + 4u, cb_at = cch_at + 4u, data_at = f + NAME + 16u;
    uint8_t *g = f ? (uint8_t *)win_pe_ptr(ctx->img, f, NAME + 16u + SIZE) : NULL;
    uint32_t v = ERROR_NOT_ENOUGH_MEMORY;
    int r = 1;
    if (!g) {
        *eax = v;
        return 1;
    }
    if (!all) {
        char *name = ARG(1) ? pe_narrow_str(a, ARG(1), -1, NULL) : NULL;
        lstrcpyn((char *)g, name ? name : "", NAME);
        win_free(name);
    }
    pe_wr32(g + NAME + 4, NAME);
    pe_wr32(g + NAME + 8, SIZE);
    if (set) {                              /* (key, name, 0, type, data, bytes) */
        const uint32_t type = ARG(3), bytes = ARG(5), n = is_text(type) ? bytes / 2u : bytes;
        const uint8_t *s = bytes && n <= SIZE ? (const uint8_t *)pe_buf(a, ARG(4), bytes) : NULL;
        if (bytes && !s) {
            v = ERROR_INVALID_PARAMETER;
        } else {
            for (uint32_t i = 0; i < n; i++)
                g[NAME + 16 + i] = is_text(type) ? (uint8_t)pe_narrow(pe_rd16(s + 2 * i)) : s[i];
            const uint32_t args[6] = { ARG(0), f, 0, type, data_at, n };
            r = call_name(a, PE_ADVAPI32, "RegSetValueExA", args, 6, &v);
        }
    } else if (all) {                       /* (key, index, name, its size, 0, type, data, bytes) */
        const uint32_t args[8] = { ARG(0), ARG(1), f, cch_at, 0, type_at, data_at, cb_at };
        r = call_name(a, PE_ADVAPI32, "RegEnumValueA", args, 8, &v);
        if (!v) {
            const uint32_t n = (uint32_t)strlen((const char *)g);
            if (get32(a, ARG(3)) <= n) {
                v = ERROR_MORE_DATA;
            } else {
                pe_widen(a, ARG(2), (const char *)g, n + 1u);
                put32(a, ARG(3), n);
                put32(a, ARG(5), pe_rd32(g + NAME));
                if (ARG(7))
                    v = value_out(a, pe_rd32(g + NAME), g + NAME + 16, pe_rd32(g + NAME + 8), ARG(6), ARG(7));
            }
        }
    } else {                                /* (key, name, 0, type, data, bytes) */
        const uint32_t args[6] = { ARG(0), f, 0, type_at, data_at, cb_at };
        r = call_name(a, PE_ADVAPI32, "RegQueryValueExA", args, 6, &v);
        if (!v) {
            put32(a, ARG(3), pe_rd32(g + NAME));
            v = value_out(a, pe_rd32(g + NAME), g + NAME + 16, pe_rd32(g + NAME + 8), ARG(4), ARG(5));
        }
    }
    pe_heap_free(ctx, ctx->heap, f);
    *eax = v;
    return r;
}

/* ---------------------------------------------------------------- the calls */

int win_pe_w32_api(pe_args *a, uint16_t service, uint32_t *eax)
{
    if (service >= WIN_PE_SERVICE_ABSENT) {
        failed(a, ERROR_CALL_NOT_IMPLEMENTED);
        *eax = (service - WIN_PE_SERVICE_ABSENT) & 0x80u ? 0xffffffffu : 0;
        return 1;
    }
    if (service >= WIN_PE_SERVICE_WIDE) {
        const unsigned i = service - WIN_PE_SERVICE_WIDE;
        if (i >= WIDES)
            return 0;
        const int r = wide_call(a, i, eax);
        if (r == 1 && wides[i].module == PE_ADVAPI32 && strlen(wides[i].spec) == 12 && ARG(9))
            put32(a, ARG(9), 2u * get32(a, ARG(9)));    /* RegQueryInfoKey's longest data */
        return r;
    }
    const unsigned fn = service - WIN_PE_SERVICE_W32;
    if (fn < W_NLS_END)
        return pe_nls(a, fn, eax);
    if (fn < W_KERNEL_END)
        return kernel(a, fn, eax);
    if (fn < W_USER_END)
        return user(a, fn, eax);
    if (fn < W_GDI_END)
        return gdi(a, fn, eax);
    if (fn < W_COUNT)
        return fns[fn].module == PE_ADVAPI32 ? registry(a, fn, eax) : spool(a, fn, eax);
    return 0;
}

#endif
