/* SPDX-License-Identifier: MIT */
#include "dos_spawn.h"
#include "dos.h"
#include "dos_mem.h"
#include "dos_phys.h"
#include <string.h>

typedef struct {
    uint8_t params[22];
    char path[DOS_SPAWN_PATH_CAP];
    uint8_t tail[128];
    uint8_t fcb[2][37];
    char canonical[DOS_SPAWN_PATH_CAP];
} spawn_block;

static int call(uint16_t seg, union REGS *r)
{
    struct SREGS s;
    segread(&s);
    s.ds = s.es = seg;
    int386x(0x21, r, r, &s);
    return !r->x.cflag;
}

static unsigned upper(unsigned c)
{
    return c >= 'a' && c <= 'z' ? c - ('a' - 'A') : c;
}

int dos_getenv_copy(const char *name, char *out, size_t cap)
{
    if (!name || !*name || strchr(name, '=') || !out || !cap) return -1;
    out[0] = 0;
    union REGS r = {0};
    r.w.ax = 0x6200;                    /* leaves CF as it was: no check */
    int386(0x21, &r, &r);
    if (!r.w.bx) return -1;
    const uint32_t psp = (uint32_t)r.w.bx << 4;
    if (psp > 0x100000u - 0x2eu) return -1;
    const uint16_t seg = dos_phys_read16(psp + 0x2cu);
    if (!seg) return 1;
    const uint32_t base = (uint32_t)seg << 4, mcb = base - 16u;
    const unsigned type = dos_phys_read8(mcb);
    uint32_t size = (uint32_t)dos_phys_read16(mcb + 3u) << 4;
    if ((type != 'M' && type != 'Z') || !dos_phys_read16(mcb + 1u) ||
        !size || size > 0x100000u - base) return -1;
    const size_t wanted = strlen(name);
    uint32_t pos = 0;
    while (pos < size) {
        if (!dos_phys_read8(base + pos)) return 1;
        const uint32_t start = pos;
        while (pos < size && dos_phys_read8(base + pos)) ++pos;
        if (pos == size) return -1;
        const uint32_t len = pos - start;
        if (wanted < len && dos_phys_read8(base + start + (uint32_t)wanted) == '=') {
            size_t i = 0;
            while (i < wanted && upper(dos_phys_read8(base + start + (uint32_t)i)) ==
                                 upper((unsigned char)name[i])) ++i;
            if (i == wanted) {
                uint32_t n = len - (uint32_t)wanted - 1u;
                if (n >= cap) return -1;
                for (uint32_t j = 0; j < n; ++j)
                    out[j] = (char)dos_phys_read8(base + start + (uint32_t)wanted + 1u + j);
                out[n] = 0;
                return 0;
            }
        }
        ++pos;
    }
    return -1;
}

static int canonical(spawn_block *b, uint16_t seg, const char *path,
                     char out[DOS_SPAWN_PATH_CAP])
{
    if (!path || !*path || strlen(path) >= sizeof b->path) return -1;
    strcpy(b->path, path);
    memset(b->canonical, 0, sizeof b->canonical);
    union REGS r = {0}; r.w.ax = 0x6000;
    r.w.si = offsetof(spawn_block, path);
    r.w.di = offsetof(spawn_block, canonical);
    if (!call(seg, &r) || !memchr(b->canonical, 0, sizeof b->canonical) ||
        b->canonical[1] != ':') return -1;
    strcpy(out, b->canonical);
    return 0;
}

int dos_canonical_path(const char *path, char out[DOS_SPAWN_PATH_CAP])
{
    spawn_block *b = dos_alloc_low(sizeof *b);
    if (!b) return -1;
    uint16_t seg = dos_ptr_segment(b);
    int rc = seg && out ? canonical(b, seg, path, out) : -1;
    dos_free_low(b);
    return rc;
}

static int regular_file(spawn_block *b, uint16_t seg, const char *path)
{
    strcpy(b->path, path);
    union REGS r = {0}; r.w.ax = 0x4300;
    r.w.dx = offsetof(spawn_block, path);
    return call(seg, &r) && !(r.w.cx & 0x18u); /* not directory or volume label */
}

static int candidate(spawn_block *b, uint16_t seg, const char *dir, size_t dn,
                     const char *name, int suffix, char out[DOS_SPAWN_PATH_CAP])
{
    static const char *const ext[] = {"", ".COM", ".EXE", ".ELF"};
    char path[DOS_SPAWN_PATH_CAP], full[DOS_SPAWN_PATH_CAP];
    const size_t nn = strlen(name);
    const int slash = dn && dir[dn-1] != '\\' && dir[dn-1] != '/' && dir[dn-1] != ':';
    for (unsigned i = 0; i < (suffix ? 4u : 1u); ++i) {
        if (dn + (size_t)slash + nn + strlen(ext[i]) >= sizeof path) continue;
        memcpy(path, dir, dn);
        size_t pos = dn;
        if (slash) path[pos++] = '\\';
        memcpy(path + pos, name, nn);
        strcpy(path + pos + nn, ext[i]);
        if (!canonical(b, seg, path, full) && regular_file(b, seg, full)) {
            strcpy(out, full);
            return 0;
        }
    }
    return 1;
}

int dos_find_program(const char *name, char out[DOS_SPAWN_PATH_CAP])
{
    if (!name || !*name || !out || strlen(name) >= DOS_SPAWN_PATH_CAP ||
        strchr(name, '*') || strchr(name, '?')) return -1;
    out[0] = 0;
    const char *base = name;
    for (const char *p = name; *p; ++p)
        if (*p == '/' || *p == '\\' || *p == ':') base = p + 1;
    if (!*base) return -1;
    int suffix = !strchr(base, '.');
    spawn_block *b = dos_alloc_low(sizeof *b);
    if (!b) return -1;
    uint16_t seg = dos_ptr_segment(b);
    int rc = -1;
    if (!seg) goto done;
    rc = candidate(b, seg, "", 0, name, suffix, out);
    if (!rc || base != name) goto done;
    char paths[1024];
    rc = dos_getenv_copy("PATH", paths, sizeof paths);
    if (rc) goto done;
    for (char *p = paths; *p;) {
        char *end = strchr(p, ';');
        size_t n = end ? (size_t)(end - p) : strlen(p);
        while (n && (*p == ' ' || *p == '\t')) ++p, --n;
        while (n && (p[n-1] == ' ' || p[n-1] == '\t')) --n;
        if (n >= 2 && p[0] == '"' && p[n-1] == '"') ++p, n -= 2;
        if (n && !candidate(b, seg, p, n, name, suffix, out)) { rc = 0; goto done; }
        if (!end) break;
        p = end + 1;
    }
    rc = 1;
done:
    dos_free_low(b);
    return rc;
}

static void farptr(uint8_t *p, uint16_t seg, unsigned off)
{
    p[0] = (uint8_t)off; p[1] = (uint8_t)(off >> 8);
    p[2] = (uint8_t)seg; p[3] = (uint8_t)(seg >> 8);
}

static int make_tail(uint8_t tail[128], const char *const args[])
{
    size_t n = 0;
    for (; args && *args; ++args) {
        const char *p = *args;
        size_t len = strlen(p);
        int quote = !len || strchr(p, ' ') || strchr(p, '\t');
        if (strchr(p, '"') || strchr(p, '\n') || strchr(p, '\r') ||
            len > 126u || 1u + len + 2u*(unsigned)quote > 126u - n) return -1;
        tail[1 + n++] = ' ';
        if (quote) tail[1 + n++] = '"';
        memcpy(tail + 1 + n, p, len); n += len;
        if (quote) tail[1 + n++] = '"';
    }
    tail[0] = (uint8_t)n; tail[1+n] = '\r';
    return 0;
}

int dos_spawnv(const char *path, const char *const args[], dos_spawn_result *result)
{
    return dos_spawnv_env(path, args, 0, result);
}

int dos_spawnv_env(const char *path, const char *const args[], uint16_t env_seg,
                   dos_spawn_result *result)
{
    if (!result) return -1;
    memset(result, 0, sizeof *result);
    if (!path || !*path || strlen(path) >= DOS_SPAWN_PATH_CAP) return -1;
    spawn_block *b = dos_alloc_low(sizeof *b);
    if (!b) { result->dos_error = 8; return -1; }
    uint16_t seg = dos_ptr_segment(b);
    int rc = -1;
    if (!seg) goto done;
    memset(b, 0, sizeof *b);
    if (make_tail(b->tail, args)) goto done;
    strcpy(b->path, path);
    memcpy(b->params, &env_seg, sizeof env_seg);
    farptr(b->params + 2, seg, offsetof(spawn_block, tail));
    farptr(b->params + 6, seg, offsetof(spawn_block, fcb[0]));
    farptr(b->params + 10, seg, offsetof(spawn_block, fcb[1]));
    union REGS r = {0};
    unsigned si = offsetof(spawn_block, tail) + 1;
    for (unsigned i = 0; i < 2; ++i) {
        r.w.ax = 0x2901; r.w.si = (uint16_t)si;
        r.w.di = (uint16_t)(offsetof(spawn_block, fcb) + i*sizeof b->fcb[0]);
        call(seg, &r); si = r.w.si;
    }
    r = (union REGS){0}; r.w.ax = 0x4b00;
    r.w.dx = offsetof(spawn_block, path); r.w.bx = offsetof(spawn_block, params);
    if (!call(seg, &r)) { result->dos_error = r.w.ax; goto done; }
    r = (union REGS){0}; r.w.ax = 0x4d00;   /* leaves CF as it was, too */
    int386(0x21, &r, &r);
    result->termination_type = r.h.ah; result->exit_code = r.h.al;
    rc = 0;
done:
    dos_free_low(b);
    return rc;
}

int dos_spawnvp(const char *name, const char *const args[], dos_spawn_result *result)
{
    if (!result) return -1;
    char path[DOS_SPAWN_PATH_CAP];
    int rc = dos_find_program(name, path);
    if (rc) {
        memset(result, 0, sizeof *result);
        if (rc == 1) result->dos_error = 2;
        return -1;
    }
    return dos_spawnv(path, args, result);
}
