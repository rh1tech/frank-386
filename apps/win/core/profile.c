/*
 * profile.c - INI files (GetPrivateProfileString, WritePrivateProfileString
 * & co.) and the Windows directory.
 *
 * A file name without a drive or directory is looked up in the Windows
 * directory, which is where WINN.EXE was started from.
 *
 * Copyright (c) 2026 murm386 contributors. MIT License.
 */
#include <stdio.h>
#include <string.h>
#include "wincore.h"

static char win_dir[96] = ".";

void win_set_home(const char *exe_path)
{
    if (!exe_path)
        return;
    int cut = -1;
    for (int i = 0; exe_path[i]; i++)
        if (exe_path[i] == '\\' || exe_path[i] == '/' || exe_path[i] == ':')
            cut = i;
#if !defined(__arm__) && !defined(__thumb__)
    if (cut < 0)
        return;                                     /* host tests: "." */
#endif
    /* keep "C:" and a root's "\", drop the last "\" */
    int n = cut < 0 ? 0 : exe_path[cut] == ':' || cut == 0 ? cut + 1 : cut;
    if (n >= (int)sizeof(win_dir))
        return;
    memcpy(win_dir, exe_path, (size_t)n);
    win_dir[n] = 0;
    if (n == 2 && win_dir[1] == ':') {              /* "C:" alone: root */
        win_dir[2] = '\\';
        win_dir[3] = 0;
    }
#if defined(__arm__) || defined(__thumb__)
    /* as Windows has it: full, from the drive, with backslashes, upper case
     * (a launcher may give "WINN.EXE", "WINDOWS/WINN.EXE", "\WINDOWS\..."),
     * so that it does not move with the current directory */
    char full[sizeof(win_dir) + 64], cwd[128];
    const char *rest = win_dir;
    for (char *p = win_dir; *p; p++)
        if (*p == '/')
            *p = '\\';
    int cn = GetCurrentDirectoryN(cwd, sizeof(cwd));
    if (win_dir[0] && win_dir[1] == ':') {
        full[0] = win_dir[0];
        full[1] = ':';
        full[2] = 0;
        rest = win_dir + 2;
        /* relative to the current directory of its drive: the current one's only */
        if (*rest != '\\' && cn >= 2 && (cwd[0] | 0x20) == (win_dir[0] | 0x20))
            lstrcpyn(full, cwd, sizeof(full));
    } else if (cn >= 2) {
        lstrcpyn(full, cwd, sizeof(full));
        if (win_dir[0] == '\\')
            full[2] = 0;
    } else {
        return;
    }
    int k = lstrlen(full);
    if (k && full[k - 1] == '\\')
        full[--k] = 0;
    while (*rest) {
        while (*rest == '\\')
            rest++;
        const char *e = rest;
        while (*e && *e != '\\')
            e++;
        int len = (int)(e - rest);
        if (len == 2 && rest[0] == '.' && rest[1] == '.') {
            while (k > 2 && full[k - 1] != '\\')
                k--;
            if (k > 2)
                k--;
            full[k] = 0;
        } else if (len && !(len == 1 && rest[0] == '.') && k + len + 1 < (int)sizeof(full)) {
            full[k++] = '\\';
            memcpy(full + k, rest, (size_t)len);
            k += len;
            full[k] = 0;
        }
        rest = e;
    }
    if (k == 2) {
        full[2] = '\\';
        full[3] = 0;
    }
    if (lstrlen(full) < (int)sizeof(win_dir)) {
        lstrcpy(win_dir, full);
        for (char *p = win_dir; *p; p++)        /* ASCII only: DOS names are OEM */
            if (*p >= 'a' && *p <= 'z')
                *p = (char)(*p - 32);
    }
#endif
}

UINT WINAPI GetWindowsDirectory(LPSTR buf, UINT size)
{
    if (buf && size)
        lstrcpyn(buf, win_dir, (int)size);
    return (UINT)lstrlen(win_dir);
}

/* the Windows directory's SYSTEM, as Windows has it (its fonts, its DLLs);
 * the Windows directory itself when there is none */
UINT WINAPI GetSystemDirectory(LPSTR buf, UINT size)
{
    char sys[sizeof(win_dir) + 8];
    win_path("SYSTEM", sys, sizeof(sys));
    int attr = lstrcmp(win_dir, ".") ? win_file_attr(sys, 0, 0) : -1;
    if (attr < 0 || !(attr & 0x10))
        return GetWindowsDirectory(buf, size);
    if (buf && size)
        lstrcpyn(buf, sys, (int)size);
    return (UINT)lstrlen(sys);
}

/* the full path of a file of the system directory's, if it is there */
static void system_file(const char *name, char *out, int size)
{
    char sys[sizeof(win_dir) + 8], alt[160];
    UINT n = GetSystemDirectory(sys, sizeof(sys));
    if (!n || !lstrcmp(sys, win_dir) || n + (UINT)lstrlen(name) + 2u > sizeof(alt))
        return;
#if defined(__arm__) || defined(__thumb__)
    wsprintf(alt, "%s\\%s", sys, name);
#else
    wsprintf(alt, "%s/%s", sys, name);
#endif
    if (win_file_attr(alt, 0, 0) >= 0)
        lstrcpyn(out, alt, size);
}

/* a file of the Windows directory's, or of the system one's when it is
 * there only (WIN.INI's fonts, DLLs): its full path */
void win_find_path(const char *name, char *out, int size)
{
    win_path(name, out, size);
    if (win_file_attr(out, 0, 0) < 0 && lstrcmp(out, name))
        system_file(name, out, size);
}

/* a native module (a display driver): the system directory is its place;
 * the Windows directory's, when it is not there */
void win_module_path(const char *name, char *out, int size)
{
    win_path(name, out, size);
    if (lstrcmp(out, name))
        system_file(name, out, size);
}

/* Full path of a file that belongs to the Windows directory. */
void win_path(const char *name, char *out, int size)
{
    int plain = 1;
    for (const char *p = name; *p; p++)
        if (*p == '\\' || *p == '/' || *p == ':')
            plain = 0;
    if (!plain || !lstrcmp(win_dir, ".")) {
        lstrcpyn(out, name, size);
        return;
    }
#if defined(__arm__) || defined(__thumb__)
    const char sep = '\\';
#else
    const char sep = '/';           /* host tests */
#endif
    int n = lstrlen(win_dir);
    lstrcpyn(out, win_dir, size);
    if (n && win_dir[n - 1] != sep && n + 1 < size) {
        out[n++] = sep;
        out[n] = 0;
    }
    if (n < size)
        lstrcpyn(out + n, name, size - n);
}

static char *trim(char *s)
{
    while (*s == ' ' || *s == '\t')
        s++;
    int n = (int)strlen(s);
    while (n && (s[n - 1] == ' ' || s[n - 1] == '\t' || s[n - 1] == '\r' || s[n - 1] == '\n'))
        s[--n] = 0;
    return s;
}

/* The last file read stays in memory: applications read their settings key
 * by key, and every key would otherwise be another pass over the SD card.
 * Writes go through the same copy. */
#define PROFILE_MAX 16384

/* The files read last (WIN.INI and SYSTEM.INI, mostly: programs go from
 * one to the other), each in a block of its own size: no file is read
 * again while the other is asked, and no large block is needed for one. */
#define CACHES 2

static struct {
    char path[128];
    char *text;                     /* NUL-terminated, NULL = no such file */
    int len, valid;
    unsigned used;
} caches[CACHES];
static unsigned cache_clock;

/* load()'s file: the slot write_profile changes */
#define cache_path  (caches[cache_at].path)
#define cache_text  (caches[cache_at].text)
#define cache_len   (caches[cache_at].len)
#define cache_valid (caches[cache_at].valid)
static int cache_at;

static const char *load(const char *file, int *len)
{
    char path[128];
    win_path(file, path, sizeof(path));
    int at = 0;
    for (int i = 0; i < CACHES; i++) {
        if (caches[i].valid && !lstrcmpi(path, caches[i].path)) {
            cache_at = i;
            caches[i].used = ++cache_clock;
            *len = cache_len;
            return cache_text;
        }
        if (!caches[i].valid || (caches[at].valid && caches[i].used < caches[at].used))
            at = i;                 /* an empty slot, or the one used longest ago */
    }
    cache_at = at;
    caches[at].used = ++cache_clock;
    win_free(cache_text);
    cache_text = NULL;
    cache_len = 0;
    cache_valid = 0;
    FILE *f = fopen(path, "rb");
    if (f) {
        long size = fseek(f, 0, SEEK_END) ? -1 : ftell(f);
        if (size < 0 || size > PROFILE_MAX)
            size = PROFILE_MAX;
        char *t = fseek(f, 0, SEEK_SET) ? NULL : (char *)win_alloc((size_t)size + 1);
        if (!t) {
            fclose(f);
            *len = 0;
            return NULL;            /* not cached: try again next time */
        }
        size_t n = fread(t, 1, (size_t)size, f);
        fclose(f);
        t[n] = 0;
        cache_text = t;
        cache_len = (int)n;
    }
    lstrcpyn(cache_path, path, sizeof(cache_path));
    cache_valid = 1;
    *len = cache_len;
    return cache_text;
}

/* Calls fn for every key of [section] (NULL: every section's name, its
 * value ""); fn returns non-zero to stop. */
static int scan(const char *file, const char *section,
                int (*fn)(const char *key, const char *val, void *ctx), void *ctx)
{
    int n;
    const char *src = load(file, &n);
    if (!src)
        return 0;
    char *text = (char *)win_alloc((size_t)n + 1);
    if (!text)
        return 0;
    memcpy(text, src, (size_t)n + 1);
    int in = 0, stop = 0;
    for (char *line = text; !stop && line && *line;) {
        char *next = line;
        while (*next && *next != '\n')
            next++;
        if (*next)
            *next++ = 0;
        char *s = trim(line);
        line = next;
        if (!*s || *s == ';')
            continue;
        if (*s == '[') {
            char *e = strchr(s, ']');
            if (e)
                *e = 0;
            if (!section)
                stop = fn(trim(s + 1), "", ctx);
            else
                in = !lstrcmpi(trim(s + 1), section);
            continue;
        }
        if (!in)
            continue;
        char *eq = strchr(s, '=');
        if (!eq)
            continue;
        *eq = 0;
        stop = fn(trim(s), trim(eq + 1), ctx);
    }
    win_free(text);
    return 1;
}

/* ---------------------------------------------------------------- writing */

static int is_space(char c) { return c == ' ' || c == '\t'; }

/* the line [p, end) without its line break; returns where the next starts */
static const char *line_end(const char *p, const char **body_end)
{
    const char *e = p;
    while (*e && *e != '\n')
        e++;
    const char *b = e;
    if (b > p && b[-1] == '\r')
        b--;
    *body_end = b;
    return *e ? e + 1 : e;
}

/* does [s, e) name a [section] / start with "key =" ? */
static int is_section(const char *s, const char *e, const char *name)
{
    while (s < e && is_space(*s))
        s++;
    if (s == e || *s != '[')
        return -1;                  /* not a section line */
    s++;
    while (s < e && is_space(*s))
        s++;
    const char *c = s;
    while (c < e && *c != ']')
        c++;
    while (c > s && is_space(c[-1]))
        c--;
    int n = lstrlen(name);
    if (c - s != n)
        return 0;
    for (int i = 0; i < n; i++) {
        char a = s[i], b = name[i];
        if (a >= 'a' && a <= 'z') a -= 32;
        if (b >= 'a' && b <= 'z') b -= 32;
        if (a != b)
            return 0;
    }
    return 1;
}

static int is_key(const char *s, const char *e, const char *key)
{
    while (s < e && is_space(*s))
        s++;
    if (s == e || *s == ';' || *s == '[')
        return 0;
    const char *q = s;
    while (q < e && *q != '=')
        q++;
    if (q == e)
        return 0;
    const char *k = q;
    while (k > s && is_space(k[-1]))
        k--;
    int n = lstrlen(key);
    if (k - s != n)
        return 0;
    for (int i = 0; i < n; i++) {
        char a = s[i], b = key[i];
        if (a >= 'a' && a <= 'z') a -= 32;
        if (b >= 'a' && b <= 'z') b -= 32;
        if (a != b)
            return 0;
    }
    return 1;
}

static void put(char *out, int *o, const char *s, int n)
{
    memcpy(out + *o, s, (size_t)n);
    *o += n;
}

/* key NULL: the whole section goes; value NULL: the key goes. */
static BOOL write_profile(const char *section, const char *key, const char *value,
                          const char *file)
{
    if (!section || !file)
        return FALSE;
    int len;
    const char *text = load(file, &len);
    if (!cache_valid)
        return FALSE;               /* out of memory reading it */
    if (!text)
        text = "", len = 0;

    /* find the section, the key line in it and the end of its last entry */
    const char *sec = NULL, *sec_end = NULL, *last = NULL, *ks = NULL, *ke = NULL;
    for (const char *p = text; *p;) {
        const char *be, *next = line_end(p, &be);
        int r = is_section(p, be, section);
        if (r >= 0) {
            if (sec && !sec_end)
                sec_end = p;
            if (r == 1 && !sec) {
                sec = p;
                last = next;
            }
        } else if (sec && !sec_end) {
            const char *q = p;
            while (q < be && is_space(*q))
                q++;
            if (q < be)
                last = next;
            if (key && !ks && is_key(p, be, key)) {
                ks = p;
                ke = next;
            }
        }
        p = next;
    }
    if (sec && !sec_end)
        sec_end = text + len;

    int extra = (int)lstrlen(section) + (key ? lstrlen(key) : 0) + (value ? lstrlen(value) : 0) + 16;
    if (len + extra > PROFILE_MAX)
        return FALSE;
    char *out = (char *)win_alloc((size_t)(len + extra + 1));
    if (!out)
        return FALSE;
    int o = 0;
    if (!key) {                                     /* delete the section */
        if (!sec) {
            win_free(out);
            return TRUE;
        }
        put(out, &o, text, (int)(sec - text));
        put(out, &o, sec_end, (int)(text + len - sec_end));
    } else if (ks) {                                /* replace or delete the key */
        put(out, &o, text, (int)(ks - text));
        if (value) {
            put(out, &o, key, lstrlen(key));
            put(out, &o, "=", 1);
            put(out, &o, value, lstrlen(value));
            put(out, &o, "\r\n", 2);
        }
        put(out, &o, ke, (int)(text + len - ke));
    } else if (!value) {                            /* nothing to delete */
        win_free(out);
        return TRUE;
    } else if (sec) {                               /* new key, after the last entry */
        put(out, &o, text, (int)(last - text));
        if (last > text && last[-1] != '\n')
            put(out, &o, "\r\n", 2);
        put(out, &o, key, lstrlen(key));
        put(out, &o, "=", 1);
        put(out, &o, value, lstrlen(value));
        put(out, &o, "\r\n", 2);
        put(out, &o, last, (int)(text + len - last));
    } else {                                        /* new section at the end */
        put(out, &o, text, len);
        if (len && text[len - 1] != '\n')
            put(out, &o, "\r\n", 2);
        if (len)
            put(out, &o, "\r\n", 2);
        put(out, &o, "[", 1);
        put(out, &o, section, lstrlen(section));
        put(out, &o, "]\r\n", 3);
        put(out, &o, key, lstrlen(key));
        put(out, &o, "=", 1);
        put(out, &o, value, lstrlen(value));
        put(out, &o, "\r\n", 2);
    }
    out[o] = 0;
    if (cache_text && o == len && !memcmp(out, text, (size_t)o)) {
        win_free(out);                              /* as it is: no write to the card */
        return TRUE;
    }

    FILE *f = fopen(cache_path, "wb");
    int ok = f && (int)fwrite(out, 1, (size_t)o, f) == o;
    if (f)
        fclose(f);
    if (!ok) {
        win_free(out);
        cache_valid = 0;            /* the file may be half written: read it again */
        return FALSE;
    }
    win_free(cache_text);
    cache_text = out;
    cache_len = o;
    return TRUE;
}

BOOL WINAPI WritePrivateProfileString(LPCSTR section, LPCSTR key, LPCSTR value, LPCSTR file)
{
    return write_profile(section, key, value, file);
}

BOOL WINAPI WriteProfileString(LPCSTR section, LPCSTR key, LPCSTR value)
{
    return write_profile(section, key, value, "WIN.INI");
}

typedef struct { const char *key; char *buf; int size; int found; int len; } pctx;

static int find_key(const char *key, const char *val, void *c)
{
    pctx *p = (pctx *)c;
    if (lstrcmpi(key, p->key))
        return 0;
    lstrcpyn(p->buf, val, p->size);
    /* a value in quotes loses them */
    int n = lstrlen(p->buf);
    if (n >= 2 && p->buf[0] == '"' && p->buf[n - 1] == '"') {
        memmove(p->buf, p->buf + 1, (size_t)(n - 2));
        p->buf[n - 2] = 0;
    }
    p->found = 1;
    return 1;
}

static int list_key(const char *key, const char *val, void *c)
{
    (void)val;
    pctx *p = (pctx *)c;
    int n = lstrlen(key);
    if (p->len + n + 2 > p->size)
        return 1;
    memcpy(p->buf + p->len, key, (size_t)n + 1);
    p->len += n + 1;
    return 0;
}

/* SYSTEM.INI's shell as a Win16 or Win32 program sees it: a setup makes its
 * groups only if it is "progman.exe", and PROG98 has PROGMAN's groups and
 * DDE */
static void shell_for_guest(char *buf, int size)
{
    const wtask *t = task_current();
    if (t && t->module && !t->entry && !lstrcmpi(buf, "prog98.exe"))
        lstrcpyn(buf, "progman.exe", size);
}

int WINAPI GetPrivateProfileString(LPCSTR section, LPCSTR key, LPCSTR def,
                                   LPSTR buf, int size, LPCSTR file)
{
    if (!buf || size <= 0)
        return 0;
    pctx p = { key, buf, size, 0, 0 };
    if (!key || !section) {           /* all keys (sections), double-NUL terminated */
        if (size < 2)
            return 0;
        scan(file, section, list_key, &p);
        buf[p.len] = 0;
        if (p.len + 1 < size)
            buf[p.len + 1] = 0;
        return p.len;
    }
    scan(file, section, find_key, &p);
    if (!p.found)
        lstrcpyn(buf, def ? def : "", size);
    else if (!lstrcmpi(key, "shell") && !lstrcmpi(section, "boot"))
        shell_for_guest(buf, size);
    return lstrlen(buf);
}

UINT WINAPI GetPrivateProfileInt(LPCSTR section, LPCSTR key, int def, LPCSTR file)
{
    char buf[32];
    if (!GetPrivateProfileString(section, key, "", buf, sizeof(buf), file) || !buf[0])
        return (UINT)def;
    const char *s = buf;
    int neg = *s == '-';
    if (neg)
        s++;
    if (*s < '0' || *s > '9')
        return (UINT)def;
    int v = 0;
    while (*s >= '0' && *s <= '9')
        v = v * 10 + (*s++ - '0');
    return (UINT)(neg ? -v : v);
}

int WINAPI GetPrivateProfileSectionNames(LPSTR buf, int size, LPCSTR file)
{
    return GetPrivateProfileString(NULL, NULL, "", buf, size, file);
}

int WINAPI GetProfileSectionNames(LPSTR buf, int size)
{
    return GetPrivateProfileString(NULL, NULL, "", buf, size, "WIN.INI");
}

int WINAPI GetProfileString(LPCSTR section, LPCSTR key, LPCSTR def, LPSTR buf, int size)
{
    return GetPrivateProfileString(section, key, def, buf, size, "WIN.INI");
}

UINT WINAPI GetProfileInt(LPCSTR section, LPCSTR key, int def)
{
    return GetPrivateProfileInt(section, key, def, "WIN.INI");
}

/* ne_guest.c: where a Win16 program's DLLs are looked for after its own
 * directory */
const char *win_ne_dll_dir(void)
{
    return win_dir;
}

/* ... and then the system directory, when there is one of its own */
const char *win_ne_dll_system_dir(void)
{
    static char dir[128];
    UINT n = GetSystemDirectory(dir, sizeof(dir));
    return n && n < sizeof(dir) && lstrcmpi(dir, win_dir) ? dir : NULL;
}
