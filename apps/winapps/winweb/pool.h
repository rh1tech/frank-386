/*
 * pool.h - the memory of one page of WINWEB.EXE: its tree, its styles and all
 * that its scripts make.
 *
 * Copyright (c) 2026 murm386 contributors. MIT License.
 */
#ifndef POOL_H
#define POOL_H
#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>

typedef struct pool pool;

pool *pool_new(unsigned kb);                    /* how much it asks for at once at first */
void pool_drop(pool *p);                        /* with all that is in it */
void *pool_get(pool *p, size_t size);           /* NULL: there is no more */
void *pool_clear(pool *p, size_t size);         /* all 0 */
void *pool_resize(pool *p, void *at, size_t size);
void pool_put(pool *p, void *at);               /* at: or NULL */
size_t pool_room(const void *at);               /* at least what was asked for */
uint32_t pool_bytes(const pool *p);

/* When there is no memory: false, it cannot make any */
extern bool (*pool_wants)(void);
extern uint32_t pool_short;                     /* how often there was none in the end */
#endif
