/* gzip, zlib or deflate (RFC 1952, 1950, 1951), unpacked in pieces of any size as
 * they arrive */
#ifndef INFLATE_H
#define INFLATE_H

#include <stdbool.h>
#include <stdint.h>
#include "../apps/api/dos_net.h"

#define INFLATE_WINDOW 32768u

struct inflate {
    int (*out)(void *context, const uint8_t *data, uint32_t len);
    void *context;
    uint8_t state;
    bool last;                          /* block */
    uint8_t flags;                      /* of the gzip header */
    uint32_t count;                     /* bytes, or code lengths, still to come */
    /* A number, bit by bit */
    uint32_t value;
    uint8_t have, need;                 /* bits; need 0: a symbol of `tree` */
    /* A symbol, bit by bit */
    uint8_t tree, length;
    uint32_t code, first, index;
    uint16_t codes[2][16];              /* how many there are of each length */
    uint16_t literals[288], distances[32];
    uint8_t lengths[320];
    uint32_t literal_codes, all_codes, filled;
    uint8_t repeated, repeat;           /* the length, and how often at least */
    uint32_t copy, distance;
    uint32_t at, given;                 /* free-running places in the window */
    uint8_t window[INFLATE_WINDOW];
};

/* format: DOS_NET_GZIP, DOS_NET_ZLIB or DOS_NET_DEFLATE. `out` gets the data; when
 * it returns 0, inflate_feed() returns -1. */
void inflate_start(struct inflate *z, int format,
                   int (*out)(void *context, const uint8_t *data, uint32_t len), void *context);
/* 0: more to come, 1: complete, -1: damaged */
int inflate_feed(struct inflate *z, const uint8_t *data, uint32_t len);

#endif
