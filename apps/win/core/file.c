/*
 * file.c - KERNEL file I/O (_lopen & co.), GetDriveType, and the native
 * directory, file and disk functions of module WINN.
 *
 * Files belong to the task that opened them and are closed when it ends,
 * as the per-task PSP does in Windows 3.x. The host build maps everything
 * to POSIX calls.
 *
 * Copyright (c) 2026 murm386 contributors. MIT License.
 */
#if !(defined(__arm__) || defined(__thumb__))
#define _GNU_SOURCE 1         /* FNM_CASEFOLD */
#endif
#include <string.h>
#include "wincore.h"

#if defined(__arm__) || defined(__thumb__)
#include <fcntl.h>
#include <io.h>
#include <dos.h>
#include <dos_guest_ptr.h>
#define F_RDWR 2
#else
#define FILE_HOST 1
#include <fcntl.h>
#include <unistd.h>
#include <dirent.h>
#include <fnmatch.h>
#include <sys/stat.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/statvfs.h>
#include <time.h>
#include <errno.h>
#define O_BINARY 0
#define F_RDWR O_RDWR
#endif

#define NFILES 48       /* files open at once, of all programs (WinBench 96's disk test: 36) */

/* DOS's error of the last directory, search, attribute, rename or delete
 * call that failed (2 no such file, 3 no such path, 5 access denied, 12h no
 * more files ...): programs act on it, an installer makes the directories
 * above only after a 3 */
static uint16_t last_error;
uint16_t win_file_error(void) { return last_error; }
enum { E_NO_FILE = 2, E_NO_PATH = 3, E_ACCESS = 5, E_NO_MEMORY = 8, E_NO_MORE = 18 };

static struct { int fd; HTASK task; uint32_t name; } files[NFILES];

/* INT 21h 5Ch: the bytes of a file one of its handles has for itself */
typedef struct file_lock {
    struct file_lock *next;
    uint32_t name, at, n;
    int fd;
} file_lock;
static file_lock *locks;

/* a file's full name as a number (two handles on one file: the same) */
static uint32_t name_hash(const char *p)
{
    uint32_t h = 2166136261u;
    for (; *p; p++) {
        char c = *p == '/' ? '\\' : *p >= 'a' && *p <= 'z' ? (char)(*p - 32) : *p;
        h = (h ^ (uint8_t)c) * 16777619u;
    }
    return h;
}

static HFILE track(int fd, uint32_t name)
{
    if (fd < 0)
        return HFILE_ERROR;
#ifdef FILE_HOST
    /* host tests: numbered as DOS numbers them, after its five standard
     * handles (3 and 4 are AUX and PRN to a program, never its files) */
    if (fd < 5) {
        int moved = fcntl(fd, F_DUPFD, 5);
        close(fd);
        if (moved < 0)
            return HFILE_ERROR;
        fd = moved;
    }
#endif
    for (int i = 0; i < NFILES; i++)
        if (!files[i].task) {
            files[i].fd = fd;
            files[i].task = GetCurrentTask();
            files[i].name = name;
            return (HFILE)fd;
        }
    close(fd);                      /* no slot: too many open files */
    return HFILE_ERROR;
}

/* no more files can be open: DOS's error 4 */
int win_file_full(void)
{
    for (int i = 0; i < NFILES; i++)
        if (!files[i].task)
            return 0;
    return 1;
}

static int tracked(HFILE f)
{
    for (int i = 0; i < NFILES; i++)
        if (files[i].task && files[i].fd == (int)f)
            return i;
    return -1;
}

static void unlock_all(int fd)
{
    for (file_lock **p = &locks; *p;) {
        file_lock *l = *p;
        if (l->fd == fd) {
            *p = l->next;
            win_free(l);
        } else {
            p = &l->next;
        }
    }
}

/* n bytes at at of an open file locked (unlock: given back, just as they
 * were locked). 0, or DOS's error: 6 no such handle, 8 no memory, 21h some
 * of them are locked already. Among WINN's programs, as SHARE has it; it
 * does not keep a program that does not ask from reading or writing them. */
int win_file_lock(HFILE f, int unlock, uint32_t at, uint32_t n)
{
    int i = tracked(f);
    if (i < 0)
        return 6;
    for (file_lock **p = &locks; *p; p = &(*p)->next) {
        file_lock *l = *p;
        if (l->name != files[i].name)
            continue;
        if (unlock) {
            if (l->fd == files[i].fd && l->at == at && l->n == n) {
                *p = l->next;
                win_free(l);
                return 0;
            }
        } else if (n && l->n && at <= l->at + (l->n - 1u) && l->at <= at + (n - 1u)) {
            return 0x21;
        }
    }
    if (unlock)
        return 0x21;
    file_lock *l = (file_lock *)win_alloc(sizeof(*l));
    if (!l)
        return 8;
    l->name = files[i].name;
    l->fd = files[i].fd;
    l->at = at;
    l->n = n;
    l->next = locks;
    locks = l;
    return 0;
}

#ifdef FILE_HOST
/* host tests: the current directory of drive C: below the test directory
 * ("" its root, else "DIR/SUB") */
static char host_cwd[128];

/* host tests: DOS paths to Linux ones; drive C: is the test directory */
static const char *host_path_to(const char *p, char *buf, int size)
{
    char absolute[256];
    if (!win_file_resolve(p, absolute, sizeof(absolute))) return NULL;
    p = absolute + 2;
    lstrcpyn(buf, ".", size);
    lstrcpyn(buf + 1, p, size - 1);
    for (char *q = buf; *q; q++)
        if (*q == '\\')
            *q = '/';
    return buf;
}

static const char *host_path(const char *p)
{
    static char buf[256];
    return host_path_to(p, buf, sizeof(buf));
}
#define open(p, ...) open(host_path(p), __VA_ARGS__)

/* a POSIX call on the path failed: DOS's error for it, FALSE */
static BOOL host_fail(const char *path)
{
    char dir[256];
    struct stat st;
    int e = errno;
    last_error = E_ACCESS;
    if (e == ENOTDIR || !path) {
        last_error = E_NO_PATH;
    } else if (e == ENOENT) {
        lstrcpyn(dir, path, sizeof(dir));
        char *slash = strrchr(dir, '/');
        if (slash)
            *slash = 0;
        last_error = slash && stat(dir, &st) ? E_NO_PATH : E_NO_FILE;
    }
    return FALSE;
}
#endif

HFILE WINAPI _lopen(LPCSTR path, int mode)
{
    char absolute[256];
    int flags = (mode & 3) == OF_WRITE ? O_WRONLY : (mode & 3) == OF_READWRITE ? F_RDWR : O_RDONLY;
    return win_file_resolve(path, absolute, sizeof(absolute)) ?
           track(open(absolute, flags | O_BINARY), name_hash(absolute)) : HFILE_ERROR;
}

/* The file is open for reading as well, as INT 21h 3Ch has it: programs
 * write to it and read the same handle back (Broderbund's installer: a file
 * it could not read meant no rights in the directory). */
HFILE WINAPI _lcreat(LPCSTR path, int attr)
{
    char absolute[256];
    (void)attr;
    return win_file_resolve(path, absolute, sizeof(absolute)) ?
           track(open(absolute, F_RDWR | O_CREAT | O_TRUNC | O_BINARY, 0644),
                 name_hash(absolute)) : HFILE_ERROR;
}

HFILE WINAPI _lclose(HFILE f)
{
    int i = tracked(f);
    if (i < 0)
        return HFILE_ERROR;
    files[i].task = 0;
    unlock_all(files[i].fd);
    return close(files[i].fd) ? HFILE_ERROR : 0;
}

/* INT 21h 45h, 46h: another handle for f's file (its position shared), or
 * the handle to (closed first if it is open) made one; HFILE_ERROR if not */
HFILE win_file_dup(HFILE f, int to)
{
    int i = tracked(f), fd;
    if (i < 0 || to == (int)f)
        return i < 0 ? HFILE_ERROR : f;
    uint32_t name = files[i].name;
    if (to >= 0 && tracked((HFILE)to) >= 0)
        _lclose((HFILE)to);
#ifdef FILE_HOST
    fd = to < 0 ? dup(files[i].fd) : dup2(files[i].fd, to);
#else
    union REGS r = { 0 };
    r.w.ax = to < 0 ? 0x4500 : 0x4600;
    r.w.bx = (uint16_t)files[i].fd;
    r.w.cx = (uint16_t)to;
    int386(0x21, &r, &r);
    fd = r.x.cflag ? -1 : to < 0 ? r.w.ax : to;
#endif
    return track(fd, name);
}

LONG WINAPI _hread(HFILE f, void *buf, LONG n)
{
    if (tracked(f) < 0 || n < 0)
        return HFILE_ERROR;
    win_busy();                     /* a program loading: the cursor follows the mouse */
    int r = (int)read((int)f, buf, (unsigned)n);
    return r < 0 ? HFILE_ERROR : r;
}

/* Nothing written makes f end at its position, shorter or longer, as INT 21h
 * 40h has it (write() itself leaves DOS out of it) */
static int end_here(HFILE f)
{
#ifdef FILE_HOST
    const off_t at = lseek((int)f, 0, SEEK_CUR);
    return at < 0 || ftruncate((int)f, at) ? -1 : 0;
#else
    union REGS r = { 0 };
    r.h.ah = 0x40;
    r.w.bx = (uint16_t)f;
    int386(0x21, &r, &r);
    return r.x.cflag ? -1 : 0;
#endif
}

LONG WINAPI _hwrite(HFILE f, const void *buf, LONG n)
{
    if (tracked(f) < 0 || n < 0)
        return HFILE_ERROR;
    if (!n)
        return end_here(f) ? HFILE_ERROR : 0;
    int r = (int)write((int)f, buf, (unsigned)n);
    return r < 0 ? HFILE_ERROR : r;
}

UINT WINAPI _lread(HFILE f, void *buf, UINT n) { return (UINT)_hread(f, buf, (LONG)n); }
UINT WINAPI _lwrite(HFILE f, const void *buf, UINT n) { return (UINT)_hwrite(f, buf, (LONG)n); }

LONG WINAPI _llseek(HFILE f, LONG off, int origin)
{
    if (tracked(f) < 0)
        return HFILE_ERROR;
    LONG r = (LONG)lseek((int)f, off, origin);
    return r < 0 ? HFILE_ERROR : r;
}

BOOL win_file_save(const char *path, const void *p, uint32_t size)
{
    HFILE f = path ? _lcreat(path, 0) : HFILE_ERROR;
    if (f == HFILE_ERROR)
        return FALSE;
    BOOL ok = !size || _hwrite(f, p, (LONG)size) == (LONG)size;
    return _lclose(f) == 0 && ok;
}

uint8_t *win_file_load_parts(const char *path, uint32_t *size, uint32_t max, uint32_t head,
                             int (*part)(void *ctx, const uint8_t *d, uint32_t size, unsigned i,
                                         uint32_t *at, uint32_t *len),
                             void *ctx)
{
    HFILE f = path ? _lopen(path, OF_READ) : HFILE_ERROR;
    if (f == HFILE_ERROR)
        return NULL;
    LONG n = _llseek(f, 0, 2);
    uint8_t *b = n > 0 && (uint32_t)n <= max && (uint32_t)n >= head ?
                 (uint8_t *)win_alloc((size_t)n) : NULL;
    if (b) {
        memset(b, 0, (size_t)n);
        if (_llseek(f, 0, 0) != 0 || _hread(f, b, (LONG)head) != (LONG)head) {
            win_free(b);
            b = NULL;
        }
    }
    for (unsigned i = 0; b; i++) {
        uint32_t at = 0, len = 0;
        int r = part(ctx, b, (uint32_t)n, i, &at, &len);
        if (!r)
            break;
        if (r < 0 || at > (uint32_t)n || len > (uint32_t)n - at ||
            _llseek(f, (LONG)at, 0) != (LONG)at || _hread(f, b + at, (LONG)len) != (LONG)len) {
            win_free(b);
            b = NULL;
        }
    }
    _lclose(f);
    if (b)
        *size = (uint32_t)n;
    return b;
}

uint8_t *win_file_load(const char *path, uint32_t *size, uint32_t max)
{
    HFILE f = path ? _lopen(path, OF_READ) : HFILE_ERROR;
    if (f == HFILE_ERROR)
        return NULL;
    LONG n = _llseek(f, 0, 2);
    uint8_t *b = n > 0 && (uint32_t)n <= max ? (uint8_t *)win_alloc((size_t)n) : NULL;
    if (b && (_llseek(f, 0, 0) != 0 || _hread(f, b, n) != n)) {
        win_free(b);
        b = NULL;
    }
    _lclose(f);
    if (b)
        *size = (uint32_t)n;
    return b;
}

/* a task ended: the files it left open are closed */
void win_files_task_ended(HTASK task)
{
    for (int i = 0; i < NFILES; i++)
        if (files[i].task == task) {
            files[i].task = 0;
            unlock_all(files[i].fd);
            close(files[i].fd);
        }
}

/* ---------------------------------------------------------------- WINN */

static int add_name(LPSTR buf, int size, int *len, const char *name)
{
    int n = lstrlen(name);
    if (*len + n + 2 > size)
        return 0;
    memcpy(buf + *len, name, (size_t)n + 1);
    *len += n + 1;
    return 1;
}

#ifdef FILE_HOST
/* "C:\\DIR\\*.EXE" -> the Linux directory in dir, the pattern returned */
static const char *host_split(LPCSTR spec, char *dir, int size)
{
    const char *pat = spec;
    for (const char *p = spec; *p; p++)
        if (*p == '\\' || *p == '/' || *p == ':')
            pat = p + 1;
    int dn = (int)(pat - spec);
    char d[256];
    if (dn >= (int)sizeof(d))
        return NULL;
    memcpy(d, spec, (size_t)dn);
    d[dn] = 0;
    if (!host_path_to(d, dir, size)) return NULL;
    if (!dir[0])
        lstrcpyn(dir, ".", size);
    return pat;
}

/* DOS wildcard match: "NAME.*" also matches "NAME" (no extension) */
static int host_match(const char *pat, const char *name)
{
    int miss = fnmatch(pat, name, FNM_CASEFOLD);
    int pl = (int)strlen(pat);
    if (miss && pl >= 2 && !strcmp(pat + pl - 2, ".*") && !strchr(name, '.')) {
        char p2[64];
        lstrcpyn(p2, pat, pl - 1 < (int)sizeof(p2) ? pl - 1 : (int)sizeof(p2));
        miss = fnmatch(p2, name, FNM_CASEFOLD);
    }
    return !miss;
}
#endif

/* Names of the entries matching spec ("C:\\WINN\\*.EXE"), NUL-separated with
 * a second NUL at the end; returns how many. attr 0: files only;
 * WIN_DIR_DIRS (0x10): subdirectories only ("." and ".." left out). The
 * whole search is done in one call, so no search state lives across task
 * switches. */
int WINAPI WinDirListAttrN(LPCSTR spec, UINT attr, LPSTR buf, int size)
{
    if (!spec || !buf || size < 2)
        return 0;
    int dirs = (attr & 0x10) != 0;
    int len = 0, count = 0;
#ifdef FILE_HOST
    char dir[256];
    const char *pat = host_split(spec, dir, sizeof(dir));
    if (!pat)
        return 0;
    DIR *d = opendir(dir);
    if (d) {
        struct dirent *e;
        while ((e = readdir(d)) != NULL) {
            if (e->d_name[0] == '.' || strchr(e->d_name, ':'))   /* "C:", "A:": drives' links */
                continue;
            if (!host_match(pat, e->d_name))
                continue;
            char full[512];
            struct stat st;
            snprintf(full, sizeof(full), "%s/%s", dir, e->d_name);
            if (stat(full, &st) || (S_ISDIR(st.st_mode) != 0) != dirs)
                continue;
            if (!add_name(buf, size, &len, e->d_name))
                break;
            count++;
        }
        closedir(d);
    }
#else
    static struct find_t ft;        /* big, keep it off the task stack */
    char absolute[256];
    if (!win_file_resolve(spec, absolute, sizeof(absolute)))
        return 0;
    for (int r = _dos_findfirst(absolute, dirs ? 0x10 : 0, &ft); !r; r = _dos_findnext(&ft)) {
        if (((ft.attrib & 0x10) != 0) != dirs || ft.name[0] == '.')
            continue;
        if (!add_name(buf, size, &len, ft.name))
            break;
        count++;
    }
#endif
    buf[len] = 0;
    return count;
}

int WINAPI WinDirListN(LPCSTR spec, LPSTR buf, int size)
{
    return WinDirListAttrN(spec, 0, buf, size);
}

/* Is the file a Windows application (an EZ image built with the SDK)? */
BOOL WINAPI IsWinAppN(LPCSTR path)
{
#ifdef FILE_HOST
    const char *base = path;
    for (const char *p = path; *p; p++)
        if (*p == '\\' || *p == '/' || *p == ':')
            base = p + 1;
    struct stat st;
    return win_host_app(base) != NULL && !stat(host_path(path), &st);
#else
    return win_ez_is_app(path);
#endif
}

/* ---------------------------------------------------------------- files and disks */

#ifndef FILE_HOST
/* DOS reads paths and writes the DTA in guest memory: a block of its own,
 * allocated on first use. */
#define DB_DTA    0u
#define DB_PATH1  128u
#define DB_PATH2  320u
#define DB_INT24  512u
#define DB_SIZE   528u
#define DB_PATHMAX 192

static uint16_t db_seg;
static unsigned char *db_mem;

static int dos_block(void)
{
    if (db_mem)
        return 1;
    union REGS r = { 0 };
    r.h.ah = 0x48;
    r.w.bx = (uint16_t)(DB_SIZE / 16u);
    int386(0x21, &r, &r);
    if (r.x.cflag)
        return 0;
    db_seg = r.w.ax;
    db_mem = (unsigned char *)dos_guest_far_ptr(db_seg, 0);
    return 1;
}

/* INT 21h with DS and ES on the block (or on seg); true without carry */
static int dos_call_seg(union REGS *r, uint16_t seg)
{
    struct SREGS s;
    segread(&s);
    s.ds = s.es = seg;
    int386x(0x21, r, r, &s);
    if (r->x.cflag)
        last_error = r->w.ax;
    return !r->x.cflag;
}

static int dos_call(union REGS *r) { return dos_call_seg(r, db_seg); }

static int dos_path(unsigned ofs, LPCSTR p)
{
    char absolute[256];
    last_error = E_NO_PATH;
    if (!win_file_resolve(p, absolute, sizeof(absolute))) return 0;
    int n = lstrlen(absolute);
    if (n >= DB_PATHMAX) return 0;
    last_error = E_NO_MEMORY;
    if (!dos_block()) return 0;
    memcpy(db_mem + ofs, absolute, (size_t)n + 1);
    return 1;
}

/* DOS's searches keep all they know in the DTA: WINN's block has it for one
 * (dta_ours), then DOS has back what it had */
typedef struct { uint16_t seg, ofs; } dos_dta;

static dos_dta dta_ours(void)
{
    union REGS r = { 0 };
    struct SREGS s;
    r.h.ah = 0x2F;
    segread(&s);
    int386x(0x21, &r, &r, &s);
    const dos_dta was = { s.es, r.w.bx };
    memset(&r, 0, sizeof(r));
    r.h.ah = 0x1A;
    r.w.dx = DB_DTA;
    dos_call(&r);
    return was;
}

static void dta_back(dos_dta was)
{
    const uint16_t error = last_error;
    union REGS r = { 0 };
    r.h.ah = 0x1A;
    r.w.dx = was.ofs;
    dos_call_seg(&r, was.seg);
    last_error = error;
}

/* first: what DB_PATH1 names; else the DTA's search goes on */
static int dos_find(int first, UINT attr)
{
    union REGS r = { 0 };
    r.h.ah = first ? 0x4E : 0x4F;
    r.w.cx = (uint16_t)(attr == 0x08 ? attr : attr & 0x16);
    r.w.dx = DB_PATH1;
    return dos_call(&r);
}

static BOOL dos_path_op(UINT ah, LPCSTR path)
{
    if (!dos_path(DB_PATH1, path))
        return FALSE;
    union REGS r = { 0 };
    r.h.ah = (uint8_t)ah;
    r.w.dx = DB_PATH1;
    return dos_call(&r);
}
#endif

/* The underlying DOS has one process-wide working directory.  WINN does not
 * switch it between tasks: every WINN path is made absolute below, using the
 * task's drive and that drive's independently maintained directory. */
static int dos_letter(char c)
{
    if (c >= 'a' && c <= 'z') c -= 'a' - 'A';
    return c >= 'A' && c <= 'Z' ? c - 'A' : -1;
}

/* On entry to WINN only: read the real DOS cwd, before virtualizing it. */
static int physical_cwd(char *buf, int size)
{
    if (size < 4) return 0;
#ifdef FILE_HOST
    buf[0] = 'C'; buf[1] = ':'; buf[2] = '\\'; buf[3] = 0;
    if (host_cwd[0]) {
        if ((int)strlen(host_cwd) + 4 > size) return 0;
        strcpy(buf + 3, host_cwd);
        for (char *p = buf; *p; p++) if (*p == '/') *p = '\\';
    }
#else
    union REGS r = { 0 };
    r.h.ah = 0x19;
    int386(0x21, &r, &r);
    buf[0] = (char)('A' + r.h.al);
    buf[1] = ':'; buf[2] = '\\'; buf[3] = 0;
    if (dos_block()) {
        memset(&r, 0, sizeof(r));
        r.h.ah = 0x47;
        r.h.dl = (uint8_t)(buf[0] - 'A' + 1);
        r.w.si = DB_PATH1;
        if (dos_call(&r)) {
            size_t n = strlen((const char *)db_mem + DB_PATH1);
            if (n + 4 > (size_t)size) return 0;
            memcpy(buf + 3, db_mem + DB_PATH1, n + 1);
        }
    }
#endif
    return 1;
}

void win_file_task_end(wtask *task)
{
    for (int i = 0; i < 26; ++i) {
        win_free(task->dos_cwd[i]);
        task->dos_cwd[i] = NULL;
    }
}

BOOL win_file_task_init(wtask *task, const wtask *parent)
{
    if (parent) {
        task->dos_drive = parent->dos_drive;
        for (int i = 0; i < 26; ++i)
            if (parent->dos_cwd[i] &&
                !(task->dos_cwd[i] = win_strdup(parent->dos_cwd[i]))) {
                win_file_task_end(task);
                return FALSE;
            }
        return TRUE;
    }
    char initial[128];
    if (!physical_cwd(initial, sizeof(initial))) return FALSE;
    int d = dos_letter(initial[0]);
    if (d < 0) return FALSE;
    task->dos_drive = (uint8_t)d;
    task->dos_cwd[d] = win_strdup(initial);
    return task->dos_cwd[d] != NULL;
}

/* Canonicalize DOS paths without touching the physical current directory.
 * C:foo uses C:'s cwd, \foo uses the current drive's root, and .. stays
 * within its drive's root.  The same function handles wildcard searches. */
BOOL win_file_resolve(LPCSTR name, LPSTR out, int size)
{
    if (!name || !out || size < 4) return FALSE;
    const wtask *t = task_current();
    int drive = t->dos_drive, specified = dos_letter(name[0]);
    const char *p = name;
    if (specified >= 0 && name[1] == ':') {
        drive = specified;
        p += 2;
    }
    if (drive < 0 || drive >= 26) return FALSE;
    char buf[256];
    int n = 3;
    buf[0] = (char)('A' + drive); buf[1] = ':'; buf[2] = '\\'; buf[3] = 0;
    int rooted = *p == '\\' || *p == '/';
    if (!rooted && t->dos_cwd[drive]) {
        n = (int)strlen(t->dos_cwd[drive]);
        if (n < 3 || n >= (int)sizeof(buf)) return FALSE;
        memcpy(buf, t->dos_cwd[drive], (size_t)n + 1);
    }
    while (*p) {
        while (*p == '\\' || *p == '/') ++p;
        if (!*p) break;
        const char *component = p;
        while (*p && *p != '\\' && *p != '/') ++p;
        int len = (int)(p - component);
        if (len == 1 && component[0] == '.') continue;
        if (len == 2 && component[0] == '.' && component[1] == '.') {
            if (n > 3) {
                while (n > 3 && buf[n-1] != '\\') --n;
                if (n > 3) --n;
                buf[n] = 0;
            }
            continue;
        }
        if (n > 3 && buf[n-1] != '\\') buf[n++] = '\\';
        if (n + len >= (int)sizeof(buf)) return FALSE;
        memcpy(buf + n, component, (size_t)len);
        n += len;
        buf[n] = 0;
    }
    if (n >= size) return FALSE;
    memcpy(out, buf, (size_t)n + 1);
    return TRUE;
}

BOOL win_file_native(LPCSTR name, LPSTR out, int size)
{
    if (!win_file_resolve(name, out, size))
        return FALSE;
#ifdef FILE_HOST
    /* host tests: "C:/DIR/FILE" (the test directory has "C:" link to
     * itself), a full path to DOS as well */
    for (char *p = out; *p; p++)
        if (*p == '\\')
            *p = '/';
#endif
    return TRUE;
}

int win_file_getcwd(int drive, LPSTR out, int size)
{
    wtask *t = task_current();
    int d = drive ? drive - 1 : t->dos_drive;
    if (!out || size < 4 || d < 0 || d >= 26) return 0;
    char root[4] = { (char)('A' + d), ':', '\\', 0 };
    const char *cwd = t->dos_cwd[d] ? t->dos_cwd[d] : root;
    int len = (int)strlen(cwd);
    if (len >= size) return 0;
    memcpy(out, cwd, (size_t)len + 1);
    return len;
}

int win_file_exe_dir(LPCSTR exe, LPSTR dir, int size)
{
    if (!win_file_resolve(exe, dir, size)) return -1;
    char *slash = NULL;
    for (char *p = dir; *p; ++p)
        if (*p == '\\')
            slash = p;
    if (!slash) return -1;
    if (slash > dir + 2)
        *slash = 0;
    else
        slash[1] = 0;            /* an executable in C:\\ (drive root) */
    return dos_letter(dir[0]);
}

void win_file_task_workdir(wtask *task, LPCSTR exe)
{
    char dir[256];
    int drive = win_file_exe_dir(exe, dir, sizeof(dir));
    if (drive < 0) return;
    char *copy = win_strdup(dir);
    if (!copy) return;
    win_free(task->dos_cwd[drive]);
    task->dos_cwd[drive] = copy;
    task->dos_drive = (uint8_t)drive;
}

/* DOS critical errors (a drive without a disk) fail the call instead of
 * asking "Abort, Retry, Fail?" on a screen in graphics mode: INT 24h points
 * at "mov al,3 / iret" in the block. DOS puts the old vector back from the
 * PSP when WINN.EXE ends.
 *
 * DOS has 20 handles for a program, five of them its standard ones: 67h
 * makes them as many as WINN's files need and a few (the table a block of
 * DOS's, freed with WINN.EXE's others). Refused, there are the 20. */
void win_files_init(void)
{
#ifndef FILE_HOST
    if (!dos_block())
        return;
    db_mem[DB_INT24] = 0xB0;
    db_mem[DB_INT24 + 1] = 0x03;
    db_mem[DB_INT24 + 2] = 0xCF;
    union REGS r = { 0 };
    r.w.ax = 0x2524;
    r.w.dx = DB_INT24;
    dos_call(&r);
    r = (union REGS){ 0 };
    r.w.ax = 0x6700;
    r.w.bx = 5 + NFILES + 4;
    int386(0x21, &r, &r);
#endif
}

#ifdef FILE_HOST
/* the directory's entry name, if attr has its kind: 1 with it in f */
static int host_entry(const char *dir, const char *name, UINT attr, WINFIND_N *f)
{
    char full[512];
    struct stat st;
    snprintf(full, sizeof(full), "%s/%s", dir, name);
    if (stat(full, &st))
        return 0;
    int isdir = S_ISDIR(st.st_mode) != 0;
    if (isdir && !(attr & 0x10))
        return 0;
    memset(f, 0, sizeof(*f));
    for (int i = 0; name[i] && i < 12; i++) {
        char c = name[i];
        f->name[i] = c >= 'a' && c <= 'z' ? (char)(c - 32) : c;
    }
    f->attr = (BYTE)(isdir ? 0x10 : 0x20);
    if (!(st.st_mode & 0200))
        f->attr |= 0x01;
    f->size = isdir ? 0 : (DWORD)st.st_size;
    struct tm *t = localtime(&st.st_mtime);
    if (t && t->tm_year >= 80) {
        f->date = (WORD)(((t->tm_year - 80) << 9) | ((t->tm_mon + 1) << 5) | t->tm_mday);
        f->time = (WORD)((t->tm_hour << 11) | (t->tm_min << 5) | (t->tm_sec / 2));
    }
    return 1;
}
#endif

/* The entries matching spec ("C:\\WINN\\*.*") with their attributes, sizes
 * and times; attr as for DOS (0x10 adds directories, 0x02 hidden, 0x04
 * system files; 0x08 alone: the volume's label). dots: with "." and "..",
 * as a program's own search has them (an empty directory is found by them:
 * installers look so whether it is there). Returns how many were stored, at
 * most max; none: win_file_error() tells why. */
int win_file_find(LPCSTR spec, UINT attr, WINFIND_N *out, int max, int dots)
{
    last_error = E_NO_PATH;
    if (!spec || !out || max <= 0)
        return 0;
    int n = 0;
#ifdef FILE_HOST
    char dir[256];
    const char *pat = host_split(spec, dir, sizeof(dir));
    DIR *d = pat ? opendir(dir) : NULL;
    if (!d)
        return 0;
    last_error = E_NO_MORE;
    struct dirent *e;
    static const char *const dot[2] = { ".", ".." };
    for (int i = 0; dots && i < 2 && n < max && strcmp(dir, "./") && strcmp(dir, "."); i++)
        if (host_match(pat, dot[i]))
            n += host_entry(dir, dot[i], attr, &out[n]);
    while (attr != 0x08 && n < max && (e = readdir(d)) != NULL) {
        if (e->d_name[0] == '.' || strlen(e->d_name) > 12 || strchr(e->d_name, ':') ||
            !host_match(pat, e->d_name))
            continue;
        n += host_entry(dir, e->d_name, attr, &out[n]);
    }
    closedir(d);
#else
    if (!dos_path(DB_PATH1, spec))
        return 0;
    const dos_dta was = dta_ours();
    for (int ok = dos_find(1, attr); ok && n < max; ok = dos_find(0, 0)) {
        const unsigned char *dta = db_mem + DB_DTA;
        if (dots || dta[30] != '.') {
            WINFIND_N *f = &out[n++];
            memset(f, 0, sizeof(*f));
            for (int i = 0; i < 12 && dta[30 + i]; i++)
                f->name[i] = (char)dta[30 + i];
            f->attr = dta[21];
            f->time = (WORD)(dta[22] | (dta[23] << 8));
            f->date = (WORD)(dta[24] | (dta[25] << 8));
            f->size = (DWORD)dta[26] | ((DWORD)dta[27] << 8) | ((DWORD)dta[28] << 16) |
                      ((DWORD)dta[29] << 24);
        }
    }
    dta_back(was);
#endif
    return n;
}

#ifdef FILE_HOST
/* the programs' last searches: what was there, and where (a program that
 * deletes a tree leaves many unfinished) */
static struct { char dir[128]; WINFIND_N *e; int n; } host_finds[2048];

int win_file_search(LPCSTR spec, UINT attr, uint8_t dta[43])
{
    enum { MOST = 4096, SLOTS = sizeof(host_finds) / sizeof(host_finds[0]) };
    static unsigned slot;
    int at = 0;
    if (spec) {
        slot = (slot + 1u) % SLOTS;
        free(host_finds[slot].e);
        host_finds[slot].n = 0;
        host_finds[slot].e = malloc(MOST * sizeof(WINFIND_N));
        if (!host_finds[slot].e)
            return 0;
        host_finds[slot].n = win_file_find(spec, attr, host_finds[slot].e, MOST, 1);
        if (!host_finds[slot].n || !win_file_resolve(spec, host_finds[slot].dir, sizeof(host_finds[slot].dir)))
            return 0;
        *(strrchr(host_finds[slot].dir, '\\') + 1) = 0;
        memset(dta, 0, 43);
        host_finds[slot].e = realloc(host_finds[slot].e, (size_t)host_finds[slot].n * sizeof(WINFIND_N));
        dta[0] = (uint8_t)slot;
        dta[1] = (uint8_t)(slot >> 8);
        dta[12] = (uint8_t)attr;
    } else {
        at = dta[13] | dta[14] << 8;
    }
    last_error = E_NO_MORE;
    const unsigned i = dta[0] | dta[1] << 8;
    while (i < SLOTS && at < host_finds[i].n) {
        WINFIND_N f = host_finds[i].e[at++];
        char full[300];
        snprintf(full, sizeof(full), "%s%.12s", host_finds[i].dir, f.name);
        if (f.name[0] != '.' && access(host_path(full), F_OK))
            continue;                       /* deleted since */
        dta[13] = (uint8_t)at;
        dta[14] = (uint8_t)(at >> 8);
        dta[21] = f.attr;
        for (int k = 0; k < 4; k++) {
            dta[22 + k] = (uint8_t)((f.time | (DWORD)f.date << 16) >> (8 * k));
            dta[26 + k] = (uint8_t)(f.size >> (8 * k));
        }
        memset(dta + 30, 0, 13);
        memcpy(dta + 30, f.name, 12);
        return 1;
    }
    return 0;
}
#else
int win_file_search(LPCSTR spec, UINT attr, uint8_t dta[43])
{
    if (spec ? !dos_path(DB_PATH1, spec) : !dos_block())
        return 0;
    const dos_dta was = dta_ours();
    if (!spec)
        memcpy(db_mem + DB_DTA, dta, 43);
    const int ok = dos_find(spec != NULL, attr);
    memcpy(dta, db_mem + DB_DTA, 43);
    dta_back(was);
    return ok;
}
#endif

/* the same for WINN's own windows: without "." and ".." */
int WINAPI WinFindFilesN(LPCSTR spec, UINT attr, WINFIND_N *out, int max)
{
    return win_file_find(spec, attr, out, max, 0);
}

BOOL WINAPI DeleteFileN(LPCSTR path)
{
    char absolute[256];
    last_error = E_NO_PATH;
    if (!win_file_resolve(path, absolute, sizeof(absolute)))
        return FALSE;
    last_error = E_ACCESS;
    if (task_ne_image_in_use(absolute))
        return FALSE;
#ifdef FILE_HOST
    return !unlink(host_path(absolute)) || host_fail(host_path(absolute));
#else
    return dos_path_op(0x41, absolute);
#endif
}

/* Renames or moves a file or directory within one drive. */
BOOL WINAPI MoveFileN(LPCSTR from, LPCSTR to)
{
#ifdef FILE_HOST
    char a[256], b[256];
    if (!from || !to || !host_path_to(from, a, sizeof(a)) || !host_path_to(to, b, sizeof(b)))
        return FALSE;
    return !rename(a, b) || host_fail(a);
#else
    if (!dos_path(DB_PATH1, from) || !dos_path(DB_PATH2, to))
        return FALSE;
    union REGS r = { 0 };
    r.h.ah = 0x56;
    r.w.dx = DB_PATH1;
    r.w.di = DB_PATH2;
    return dos_call(&r);
#endif
}

BOOL WINAPI CreateDirectoryN(LPCSTR path)
{
#ifdef FILE_HOST
    if (path && !mkdir(host_path(path), 0755))
        return TRUE;
    host_fail(path ? host_path(path) : NULL);
    if (last_error == E_NO_FILE)
        last_error = E_NO_PATH;
    return FALSE;
#else
    return dos_path_op(0x39, path);
#endif
}

BOOL WINAPI RemoveDirectoryN(LPCSTR path)
{
#ifdef FILE_HOST
    if (path && !rmdir(host_path(path)))
        return TRUE;
    host_fail(path ? host_path(path) : NULL);
    if (last_error == E_NO_FILE)
        last_error = E_NO_PATH;
    return FALSE;
#else
    return dos_path_op(0x3A, path);
#endif
}

/* Free and total bytes of a drive (0 the current one, 1 A:, ...). */
UINT win_file_temp_name(UINT drive, LPCSTR prefix_in, UINT unique, LPSTR out)
{
    char prefix[4], dir[128], path[160];
    lstrcpyn(prefix, prefix_in ? prefix_in : "", sizeof(prefix));
    if (drive & 0x80) {
        const UINT letter = drive & 0x7f;
        wsprintf(dir, "%c:", letter ? win_file_upper((uint8_t)letter, 1) :
                                      'A' + win_file_drive(-1));
    } else {
        UINT n = GetWindowsDirectory(dir, sizeof(dir));
        if (!n || n > sizeof(dir) - 7)
            return 0;
        if (dir[n - 1] != '\\' && dir[n - 1] != '/')
            lstrcat(dir, "\\");
        lstrcat(dir, "TEMP");
        int attr = win_file_attr(dir, 0, 0);
        if ((attr < 0 && !CreateDirectoryN(dir)) || (attr >= 0 && !(attr & 0x10)))
            return 0;
        lstrcat(dir, "\\");
    }
    uint16_t num = unique ? (uint16_t)unique : (uint16_t)GetTickCount();
    for (int tries = 0; tries < 256; tries++, num++) {
        if (!num)
            num = 1;
        wsprintf(path, "%s~%s%04X.TMP", dir, prefix, num);
        if (unique)
            break;
        HFILE f = _lopen(path, OF_READ);
        if (f != HFILE_ERROR) {
            _lclose(f);
            continue;
        }
        f = _lcreat(path, 0);
        if (f == HFILE_ERROR)
            return 0;
        _lclose(f);
        break;
    }
    lstrcpyn(out, path, 144);
    return num;
}

BOOL WINAPI GetDiskFreeSpaceN(int drive, DWORD *free_bytes, DWORD *total_bytes)
{
#ifdef FILE_HOST
    struct statvfs v;
    if (drive != 0 && drive != 3)
        return FALSE;
    if (statvfs(".", &v))
        return FALSE;
    unsigned long long f = (unsigned long long)v.f_bavail * v.f_frsize;
    unsigned long long t = (unsigned long long)v.f_blocks * v.f_frsize;
    if (free_bytes) *free_bytes = f > 0xFFFFFFFFull ? 0xFFFFFFFFu : (DWORD)f;
    if (total_bytes) *total_bytes = t > 0xFFFFFFFFull ? 0xFFFFFFFFu : (DWORD)t;
    return TRUE;
#else
    union REGS r = { 0 };
    r.h.ah = 0x36;
    r.h.dl = (uint8_t)(drive ? drive : win_file_drive(-1) + 1);
    int386(0x21, &r, &r);
    if (r.w.ax == 0xFFFF)
        return FALSE;
    DWORD cluster = (DWORD)r.w.ax * r.w.cx;
    if (free_bytes) *free_bytes = cluster * r.w.bx;
    if (total_bytes) *total_bytes = cluster * r.w.dx;
    return TRUE;
#endif
}

/* The current directory with its drive: "C:\\WINN". */
int WINAPI GetCurrentDirectoryN(LPSTR buf, int size)
{
    return win_file_getcwd(0, buf, size);
}

/* INT 2Fh 15xxh, MSCDEX's (SHSUCDX's), what there is without a buffer: 1500h
 * the number of CD-ROM drives (BX) and the first (CX), 150Bh whether CX is
 * one, 150Ch the version. The registers as without anyone to answer
 * otherwise. */
void win_file_mscdex(uint16_t *ax, uint16_t *bx, uint16_t *cx)
{
#ifndef FILE_HOST
    union REGS r = { 0 };
    r.w.ax = *ax;
    r.w.bx = *bx;
    r.w.cx = *cx;
    int386(0x2F, &r, &r);
    *ax = r.w.ax;
    *bx = r.w.bx;
    *cx = r.w.cx;
#else
    if (*ax == 0x1500)
        *bx = 0;
    (void)cx;
#endif
}

#ifndef FILE_HOST
static int is_cdrom(int drive)
{
    uint16_t ax = 0x1500, bx = 0, cx = 0;
    win_file_mscdex(&ax, &bx, &cx);
    if (!bx)
        return 0;
    ax = 0x150B;
    bx = 0;
    cx = (uint16_t)drive;
    win_file_mscdex(&ax, &bx, &cx);
    return bx == 0xADAD && ax != 0;
}
#endif

/* KERNEL: 0 no such drive, DRIVE_REMOVABLE, DRIVE_FIXED, DRIVE_REMOTE,
 * DRIVE_CDROM (drive 0 is A:). */
UINT WINAPI GetDriveType(int drive)
{
#ifdef FILE_HOST
    return drive == 2 ? DRIVE_FIXED : 0;
#else
    if (drive < 0 || drive >= 26)
        return 0;
    union REGS r = { 0 };
    r.w.ax = 0x4409;                        /* device remote? */
    r.h.bl = (uint8_t)(drive + 1);
    int386(0x21, &r, &r);
    /* 4409h may fail for an invalid or not-ready drive, or because
     * the DOS implementation lacks this IOCTL. An error does not prove
     * that the drive exists, much less that it has fixed media. */
    if (r.x.cflag && r.w.ax == 0x0f)    /* invalid drive */
        return 0;
    if (!r.x.cflag && (r.w.dx & 0x1000))    /* a CD-ROM's is as the network's to DOS */
        return is_cdrom(drive) ? DRIVE_CDROM : DRIVE_REMOTE;
    memset(&r, 0, sizeof(r));
    r.w.ax = 0x4408;                        /* removable media? */
    r.h.bl = (uint8_t)(drive + 1);
    int386(0x21, &r, &r);
    if (r.x.cflag)
        return 0;
    if (r.w.ax == 0)
        return DRIVE_REMOVABLE;
    if (r.w.ax == 1)
        return DRIVE_FIXED;
    return 0;
#endif
}

/* ---------------------------------------------------------------- DOS for Win16 programs */

/* What a Win16 program asks DOS for (INT 21h, ne_guest_int21.c) beyond
 * the functions above, with DOS's meaning. */

/* INT 21h 3Bh: the current directory of the path's drive */
BOOL win_file_chdir(LPCSTR path)
{
    char absolute[256];
    if (!win_file_resolve(path, absolute, sizeof(absolute))) return FALSE;
    int attr = win_file_attr(absolute, 0, 0);
    if (attr < 0 || !(attr & 0x10)) return FALSE;
    int d = dos_letter(absolute[0]);
    if (d < 0) return FALSE;
    char *copy = win_strdup(absolute);
    if (!copy) return FALSE;
    wtask *task = task_current();
    win_free(task->dos_cwd[d]);
    task->dos_cwd[d] = copy;
    return TRUE;
}

/* the program has the caller's directories, and its own drive's one is dir
 * for as long as it starts */
UINT WINAPI WinExecInN(LPCSTR cmd, UINT show, LPCSTR dir)
{
    char path[256];
    wtask *task = task_current();
    const int attr = dir && dir[0] && win_file_resolve(dir, path, sizeof(path)) ? win_file_attr(path, 0, 0) : -1;
    const int d = attr >= 0 && (attr & 0x10) ? dos_letter(path[0]) : -1;
    char *copy = d >= 0 ? win_strdup(path) : NULL;
    if (!copy)
        return WinExec(cmd, show);
    char *was = task->dos_cwd[d];
    const uint8_t drive = task->dos_drive;
    task->dos_cwd[d] = copy;
    task->dos_drive = (uint8_t)d;
    win_exec_keep_dir = 1;
    UINT rc = WinExec(cmd, show);
    win_free(task->dos_cwd[d]);
    task->dos_cwd[d] = was;
    task->dos_drive = drive;
    return rc;
}

/* INT 21h 19h (set < 0: the current drive, 0 A:) and 0Eh (select drive
 * set: the number of drives) */
int win_file_drive(int set)
{
    wtask *task = task_current();
    if (set < 0) return task->dos_drive;
#ifdef FILE_HOST
    if (set == 2) task->dos_drive = (uint8_t)set;
    return 26;
#else
    /* Query the number of drives without changing DOS's actual drive. */
    union REGS r = { 0 };
    r.h.ah = 0x19;
    int386(0x21, &r, &r);
    uint8_t physical = r.h.al;
    r.h.ah = 0x0E;
    r.h.dl = physical;
    int386(0x21, &r, &r);
    int count = r.h.al;
    if (set >= 0 && set < count && GetDriveType(set))
        task->dos_drive = (uint8_t)set;
    return count;
#endif
}

/* INT 21h 3305h: the drive DOS started from, 1 is A */
int win_file_boot_drive(void)
{
#ifdef FILE_HOST
    return 3;
#else
    union REGS r = { 0 };
    r.w.ax = 0x3305;
    int386(0x21, &r, &r);
    return r.h.dl ? r.h.dl : 3;
#endif
}

/* INT 21h 43h: a file's attributes (set: changed to attr); -1 if there is
 * no such file */
int win_file_attr(LPCSTR path, int set, UINT attr)
{
    if (!path)
        return -1;
#ifdef FILE_HOST
    struct stat st;
    const char *h = host_path(path);
    if (stat(h, &st)) {
        host_fail(h);
        return -1;
    }
    if (set) {
        mode_t m = attr & 0x01 ? st.st_mode & ~0222u : st.st_mode | 0200u;
        return chmod(h, m) ? -1 : (int)attr;
    }
    return (S_ISDIR(st.st_mode) ? 0x10 : 0x20) | (st.st_mode & 0200 ? 0 : 0x01);
#else
    if (!dos_path(DB_PATH1, path))
        return -1;
    union REGS r = { 0 };
    r.w.ax = set ? 0x4301 : 0x4300;
    r.w.cx = (uint16_t)attr;
    r.w.dx = DB_PATH1;
    return dos_call(&r) ? (set ? (int)attr : r.w.cx) : -1;
#endif
}

/* Windows 95's KERNEL: DOS's names are short already; the path as given
 * if it is there (its length; the size it needs when buf is too small) */
UINT WINAPI GetShortPathName(LPCSTR path, LPSTR out, UINT size)
{
    char absolute[256];
    if (!path || !win_file_resolve(path, absolute, sizeof(absolute)) ||
        win_file_attr(absolute, 0, 0) < 0)
        return 0;
    UINT n = (UINT)lstrlen(path);
    if (!out || size <= n)
        return n + 1;
    lstrcpy(out, path);
    return n;
}

/* the DOS attributes; 0xFFFFFFFF: no such file */
DWORD WINAPI GetFileAttributes(LPCSTR path)
{
    char absolute[256];
    int a = path && win_file_resolve(path, absolute, sizeof(absolute)) ?
            win_file_attr(absolute, 0, 0) : -1;
    return a < 0 ? 0xFFFFFFFFUL : (DWORD)a;
}

BOOL WINAPI SetFileAttributes(LPCSTR path, DWORD attr)
{
    char absolute[256];
    return path && win_file_resolve(path, absolute, sizeof(absolute)) &&
           win_file_attr(absolute, 1, (UINT)(attr & 0x27)) >= 0;
}

BOOL WINAPI SetFileDateN(HFILE f, WORD date, WORD time) { return win_file_time(f, 1, &date, &time); }

/* INT 21h 57h: an open file's date and time (set: changed to them) */
BOOL win_file_time(HFILE f, int set, WORD *date, WORD *time_)
{
    if (tracked(f) < 0 || !date || !time_)
        return FALSE;
#ifdef FILE_HOST
    struct stat st;
    if (fstat((int)f, &st))
        return FALSE;
    if (set) {
        struct tm tm;
        memset(&tm, 0, sizeof(tm));
        tm.tm_year = (*date >> 9) + 80;
        tm.tm_mon = ((*date >> 5) & 15) - 1;
        tm.tm_mday = *date & 31;
        tm.tm_hour = *time_ >> 11;
        tm.tm_min = (*time_ >> 5) & 63;
        tm.tm_sec = (*time_ & 31) * 2;
        tm.tm_isdst = -1;
        struct timespec ts[2];
        ts[0].tv_sec = ts[1].tv_sec = mktime(&tm);
        ts[0].tv_nsec = ts[1].tv_nsec = 0;
        return !futimens((int)f, ts);
    }
    struct tm *t = localtime(&st.st_mtime);
    if (!t || t->tm_year < 80) {
        *date = (1 << 5) | 1;
        *time_ = 0;
    } else {
        *date = (WORD)(((t->tm_year - 80) << 9) | ((t->tm_mon + 1) << 5) | t->tm_mday);
        *time_ = (WORD)((t->tm_hour << 11) | (t->tm_min << 5) | (t->tm_sec / 2));
    }
    return TRUE;
#else
    union REGS r = { 0 };
    r.w.ax = set ? 0x5701 : 0x5700;
    r.w.bx = (uint16_t)f;
    r.w.cx = *time_;
    r.w.dx = *date;
    int386(0x21, &r, &r);
    if (r.x.cflag)
        return FALSE;
    if (!set) {
        *time_ = r.w.cx;
        *date = r.w.dx;
    }
    return TRUE;
#endif
}

/* The DOS environment WINN.EXE got ("NAME=value" strings, each with its
 * NUL, and an empty one at the end) into buf; its bytes, 0 if it does not
 * fit. */
/* DOS's code pages (INT 21h 66h): the active one and the system's (set:
 * the active one made *active); 0 if DOS has none (no NLSFUNC, an older
 * DOS) */
int win_file_codepage(int set, UINT *active, UINT *system)
{
#ifdef FILE_HOST
    if (set)
        return *active == 866;
    *active = *system = 866;            /* WINN's OEM glyphs' */
    return 1;
#else
    union REGS r = { 0 };
    r.w.ax = set ? 0x6602 : 0x6601;
    r.w.bx = set ? (uint16_t)*active : 0;
    int386(0x21, &r, &r);
    if (r.w.cflag)
        return 0;
    if (!set) {
        *active = r.w.bx;
        *system = r.w.dx;
    }
    return 1;
#endif
}

/* DOS's country data (INT 21h 38h, 65h) into buf, at most n (128) bytes.
 * fn 38h: *bx the country (0 the one that is set; back: its code), 34
 * bytes; else AX: 6501h ... 6507h, *bx the code page, dx the country. The
 * tables' addresses in it are DOS's own, for real mode. 0: buf has it, else
 * DOS's error */
int win_file_country(int fn, UINT *bx, UINT dx, uint8_t *buf, UINT n)
{
    if (n > 128)
        n = 128;
    memset(buf, 0, n);
#ifdef FILE_HOST
    static const uint8_t us[34] = { 0, 0, '$', 0, 0, 0, 0, ',', 0, '.', 0, '-', 0, ':', 0,
                                    0, 2, 0, 0, 0, 0, 0, ',' };
    static const uint8_t head[7] = { 1, 38, 0, 1, 0, 866 & 0xff, 866 >> 8 };
    if (fn != 0x38 && (fn != 0x6501 || n < 41))
        return 2;
    if (fn == 0x38) {
        *bx = 1;
        memcpy(buf, us, n < 34 ? n : 34);
    } else {
        memcpy(buf, head, 7);
        memcpy(buf + 7, us, 34);
    }
    (void)dx;
    return 0;
#else
    if (!dos_block())
        return 8;
    union REGS r = { 0 };
    r.w.ax = (uint16_t)fn;
    r.w.bx = (uint16_t)*bx;
    r.w.dx = (uint16_t)dx;
    r.w.cx = (uint16_t)n;
    r.w.di = DB_DTA;
    if (fn == 0x38) {
        r.w.ax = *bx < 0xff ? (uint16_t)(0x3800u | *bx) : 0x38ff;
        r.w.dx = DB_DTA;
    }
    memset(db_mem + DB_DTA, 0, n);
    if (!dos_call(&r))
        return r.w.ax ? r.w.ax : 2;
    if (fn == 0x38)
        *bx = r.w.bx;
    memcpy(buf, db_mem + DB_DTA, n);
    return 0;
#endif
}

uint8_t win_file_upper(uint8_t c, int name)
{
#ifdef FILE_HOST
    (void)name;                         /* code page 866 */
    return (uint8_t)((c >= 'a' && c <= 'z') || (c >= 0xa0 && c <= 0xaf) ? c - 32 :
                     c >= 0xe0 && c <= 0xef ? c - 80 : c >= 0xf0 && c <= 0xf7 ? c & 0xfe : c);
#else
    if (c < 0x80)
        return c >= 'a' && c <= 'z' ? (uint8_t)(c - 32) : c;
    union REGS r = { 0 };
    r.w.ax = name ? 0x65a0 : 0x6520;
    r.w.dx = c;
    int386(0x21, &r, &r);
    return r.w.cflag ? c : r.h.dl;
#endif
}

int win_file_environment(char *buf, int size)
{
    if (!buf || size < 2)
        return 0;
#ifdef FILE_HOST
    static const char env[] = "COMSPEC=C:\\COMMAND.COM\0PATH=C:\\\0TEMP=C:\\\0";
    if (size < (int)sizeof(env))
        return 0;
    memcpy(buf, env, sizeof(env));
    return (int)sizeof(env);
#else
    union REGS r = { 0 };
    r.h.ah = 0x62;                          /* WINN.EXE's PSP */
    int386(0x21, &r, &r);
    const uint8_t *psp = (const uint8_t *)dos_guest_far_ptr(r.w.bx, 0);
    uint16_t seg = (uint16_t)(psp[0x2C] | psp[0x2D] << 8);
    if (!seg)
        return 0;
    const char *env = (const char *)dos_guest_far_ptr(seg, 0);
    int n = 0;
    while (n + 1 < 32768 && (env[n] || env[n + 1]))
        n++;
    n = env[0] ? n + 2 : 1;                 /* the last string's NUL, the empty one */
    if (n > size)
        return 0;
    memcpy(buf, env, (size_t)n);
    return n;
#endif
}

/* ---------------------------------------------------------------- OpenFile */

/* a name made full: the current directory's, with the drive, upper case */
static void full_path(const char *name, char *out, int cap)
{
    if (!win_file_resolve(name, out, cap)) {
        if (cap > 0) out[0] = 0;
        return;
    }
    /* OF_PARSE of an empty string is the task's working directory. */
    int n = lstrlen(out);
    if (!name[0] && n > 3 && n + 1 < cap) {
        out[n++] = '\\';
        out[n] = 0;
    }
    for (char *p = out; *p; ++p)
        if (*p >= 'a' && *p <= 'z')
            *p -= 'a' - 'A';
}

/* KERNEL.74: the file opened (created, only looked for, deleted, its name
 * only made full), found in the current directory, the Windows one or the
 * system one; the OFSTRUCT filled (OF_REOPEN: its name the one opened) */
HFILE WINAPI OpenFile(LPCSTR given, OFSTRUCT *of, UINT mode)
{
    enum { E_NO_FILE = 2, E_ACCESS = 5 };
    char name[128], path[128];
    if (mode & OF_REOPEN)
        lstrcpyn(name, of->szPathName, sizeof(name));
    else
        lstrcpyn(name, given ? given : "", sizeof(name));
    memset(of, 0, sizeof(*of));
    full_path(name, path, sizeof(path));
    HFILE f = HFILE_ERROR;
    WORD err = 0;
    if (mode & OF_PARSE) {
        f = 0;
    } else if (mode & OF_DELETE) {
        f = DeleteFileN(path) ? 1 : HFILE_ERROR;
        err = E_NO_FILE;
    } else if (mode & OF_CREATE) {
        f = _lcreat(path, 0);           /* for reading and writing, whatever the mode */
        err = E_ACCESS;
    } else {
        f = _lopen(path, mode & 3);
        for (int pass = 0; f == HFILE_ERROR && pass < 2 && !(name[0] && name[1] == ':') &&
                           name[0] != '\\'; pass++) {
            char dir[128], in[160];     /* not here: in the Windows, the system directory */
            UINT n = pass ? GetSystemDirectory(dir, sizeof(dir)) : GetWindowsDirectory(dir, sizeof(dir));
            if (n && n < sizeof(dir) - 14) {
                wsprintf(in, dir[n - 1] == '\\' ? "%s%s" : "%s\\%s", dir, name);
                full_path(in, path, sizeof(path));
                f = _lopen(path, mode & 3);
            }
        }
        err = win_file_attr(path, 0, 0) < 0 ? E_NO_FILE : E_ACCESS;
        if (f != HFILE_ERROR && (mode & OF_EXIST)) {
            WORD date = 0, time_ = 0;
            win_file_time(f, 0, &date, &time_);
            of->reserved[0] = (BYTE)date;
            of->reserved[1] = (BYTE)(date >> 8);
            of->reserved[2] = (BYTE)time_;
            of->reserved[3] = (BYTE)(time_ >> 8);
            _lclose(f);
        }
    }
    of->cBytes = (BYTE)sizeof(*of);
    of->fFixedDisk = path[0] >= 'C';        /* a fixed disk */
    of->nErrCode = f == HFILE_ERROR ? err : 0;
    lstrcpyn(of->szPathName, path, sizeof(of->szPathName));
    return f;
}
