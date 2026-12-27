/*
 * pool.c - the memory of one page of WINWEB.EXE.
 *
 * malloc() looks through a list of all blocks there are. For the tens of
 * thousands of small ones that a page and its scripts ask for this takes too
 * long, so they come out of large blocks here: free ones of a size stand in a
 * list. A page's memory goes at once, without looking at what is in it.
 *
 * Copyright (c) 2026 murm386 contributors. MIT License.
 */
#include <stdlib.h>
#include <string.h>
#include "pool.h"

#define CHUNK       65536u              /* the largest; the first ones can be smaller */
#define SMALL       4096u               /* with its head; larger ones are malloc()'s */
#define SIZES       32
#define LARGE       0xFFFFFFFFu
#define RESERVE     (160u * 1024u)      /* that stays for the windows and the network */

typedef struct chunk { struct chunk *next; uint32_t used, size; } chunk;

/* Before each block: the number of its size. The first one begins 4 bytes after
 * a multiple of 8, and all are multiples of 16, so what follows the head is
 * aligned to 8. */
typedef struct head { uint32_t size; } head;

typedef struct large {
    struct large *next, *prev;
    uint32_t bytes, head;               /* LARGE */
} large;

typedef struct empty { struct empty *next; } empty;

struct pool {
    chunk *chunks;
    large *larges;
    empty *lists[SIZES];
    uint32_t bytes;
    uint32_t next;                      /* the size of the next chunk */
};

bool (*pool_wants)(void);
uint32_t pool_short;

/* 16, 32 ... 256, then four between a power of two and the next */
static unsigned size_of(uint32_t bytes)
{
    if (bytes <= 256)
        return (bytes + 15) / 16 - 1;
    unsigned shift = 6, first = 16;
    while (bytes > 8u << shift) {
        shift++;
        first += 4;
    }
    return first + ((bytes - 1) >> shift) - 4;
}

static uint32_t bytes_of(unsigned size)
{
    return size < 16 ? (size + 1) * 16 : (5u + (size & 3)) << (6 + (size - 16) / 4);
}

/* From malloc(), and only if something is left for the others */
static void *more(uint32_t bytes)
{
    for (;;) {
        void *at = malloc(bytes), *rest = at ? malloc(RESERVE) : NULL;
        free(rest);
        if (rest)
            return at;
        free(at);
        if (!pool_wants || !pool_wants()) {
            pool_short++;
            return NULL;
        }
    }
}

pool *pool_new(unsigned kb)
{
    pool *p = (pool *)calloc(1, sizeof(pool));
    if (p)
        p->next = kb * 1024;
    return p;
}

void pool_drop(pool *p)
{
    if (!p)
        return;
    while (p->chunks) {
        chunk *c = p->chunks;
        p->chunks = c->next;
        free(c);
    }
    while (p->larges) {
        large *l = p->larges;
        p->larges = l->next;
        free(l);
    }
    free(p);
}

static void *large_get(pool *p, size_t size)
{
    if (size > 0x7FFFFFFFu - sizeof(large))
        return NULL;
    large *l = (large *)more((uint32_t)(size + sizeof(large)));
    if (!l)
        return NULL;
    l->prev = NULL;
    l->next = p->larges;
    if (l->next)
        l->next->prev = l;
    p->larges = l;
    l->bytes = (uint32_t)size;
    l->head = LARGE;
    p->bytes += l->bytes;
    return l + 1;
}

void *pool_get(pool *p, size_t size)
{
#ifndef POOL_PLAIN                      /* a test: each block is malloc()'s own */
    if (size + sizeof(head) <= SMALL) {
        const unsigned kind = size_of((uint32_t)(size + sizeof(head)));
        const uint32_t bytes = bytes_of(kind);
        empty *e = p->lists[kind];
        if (e) {
            p->lists[kind] = e->next;
            return e;
        }
        chunk *c = p->chunks;
        if (!c || c->size - c->used < bytes) {
            /* The rest of the last one is for smaller blocks */
            for (unsigned k = kind; c && k--; )
                while (c->size - c->used >= bytes_of(k)) {
                    head *h = (head *)((uint8_t *)c + c->used);
                    c->used += bytes_of(k);
                    h->size = k;
                    e = (empty *)(h + 1);
                    e->next = p->lists[k];
                    p->lists[k] = e;
                }
            c = (chunk *)more(p->next);
            if (!c)
                return NULL;
            c->next = p->chunks;
            c->used = ((sizeof(chunk) + 7) & ~7u) + 8 - sizeof(head);
            p->chunks = c;
            c->size = p->next;
            p->bytes += c->size;
            if (p->next < CHUNK)
                p->next *= 2;
        }
        head *h = (head *)((uint8_t *)c + c->used);
        c->used += bytes;
        h->size = kind;
        return h + 1;
    }
#endif
    return large_get(p, size);
}

void *pool_clear(pool *p, size_t size)
{
    void *at = pool_get(p, size);
    if (at)
        memset(at, 0, size);
    return at;
}

void pool_put(pool *p, void *at)
{
    if (!at)
        return;
    const uint32_t kind = ((head *)at)[-1].size;
    if (kind == LARGE) {
        large *l = (large *)at - 1;
        if (l->next)
            l->next->prev = l->prev;
        if (l->prev)
            l->prev->next = l->next;
        else
            p->larges = l->next;
        p->bytes -= l->bytes;
        free(l);
    } else {
        empty *e = (empty *)at;
        e->next = p->lists[kind];
        p->lists[kind] = e;
    }
}

size_t pool_room(const void *at)
{
    const uint32_t kind = ((const head *)at)[-1].size;
    return kind == LARGE ? ((const large *)at)[-1].bytes : bytes_of(kind) - sizeof(head);
}

void *pool_resize(pool *p, void *at, size_t size)
{
    if (!at)
        return pool_get(p, size);
    const size_t room = pool_room(at);
    if (size <= room && (room <= 64 || size >= room / 2))
        return at;
    void *to = pool_get(p, size);
    if (!to)
        return size <= room ? at : NULL;
    memcpy(to, at, size < room ? size : room);
    pool_put(p, at);
    return to;
}

uint32_t pool_bytes(const pool *p) { return p->bytes; }
