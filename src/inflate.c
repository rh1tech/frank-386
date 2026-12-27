/*
 * gzip, zlib and deflate (RFC 1952, 1950, 1951), unpacked in pieces of any size
 * as they arrive.
 *
 * Every bit moves a state machine, so it can stop anywhere and needs no input
 * buffer. That is slow for a decompressor, but the data comes at 20 KB/s.
 * The checksum at the end is not looked at.
 */
#include <stddef.h>
#include <string.h>

#include "inflate.h"

enum {
    HEAD, EXTRA_LENGTH, EXTRA, NAME, COMMENT, HEAD_CRC,         /* gzip, in bytes */
    ZLIB_HEAD,                                                  /* zlib, in bytes */
    STORED_LENGTH, STORED,                                      /* a block, in bytes */
    BLOCK, COUNTS, CODE_LENGTHS, LENGTHS, REPEAT,               /* in bits */
    SYMBOL, LENGTH_EXTRA, DISTANCE, DISTANCE_EXTRA,
    FINISHED
};

enum { HAS_CRC = 2, HAS_EXTRA = 4, HAS_NAME = 8, HAS_COMMENT = 16 };

static void expect(struct inflate *z, uint8_t state, uint8_t bits)
{
    z->state = state;
    z->need = bits;
}

void inflate_start(struct inflate *z, int format,
                   int (*out)(void *context, const uint8_t *data, uint32_t len), void *context)
{
    memset(z, 0, offsetof(struct inflate, window));
    z->out = out;
    z->context = context;
    if (format == DOS_NET_DEFLATE)
        expect(z, BLOCK, 3);
    else
        z->state = format == DOS_NET_ZLIB ? ZLIB_HEAD : HEAD;
}

static bool give(struct inflate *z)
{
    while (z->given != z->at) {
        const uint32_t from = z->given % INFLATE_WINDOW;
        uint32_t n = z->at - z->given;
        if (n > INFLATE_WINDOW - from)
            n = INFLATE_WINDOW - from;
        if (!z->out(z->context, z->window + from, n))
            return false;
        z->given += n;
    }
    return true;
}

static bool put(struct inflate *z, uint8_t c)
{
    if (z->at - z->given == INFLATE_WINDOW && !give(z))
        return false;
    z->window[z->at++ % INFLATE_WINDOW] = c;
    return true;
}

static bool copy(struct inflate *z)
{
    if (z->distance > z->at || z->distance > INFLATE_WINDOW)
        return false;
    while (z->copy--)
        if (!put(z, z->window[(z->at - z->distance) % INFLATE_WINDOW]))
            return false;
    return true;
}

/* The canonical code with these lengths */
static bool build(struct inflate *z, unsigned tree, const uint8_t *lengths, unsigned n)
{
    uint16_t *const codes = z->codes[tree], *const symbols = tree ? z->distances : z->literals;
    uint16_t offset[16];
    memset(z->codes[tree], 0, sizeof(z->codes[tree]));
    for (unsigned i = 0; i < n; ++i)
        ++codes[lengths[i]];
    codes[0] = 0;
    int left = 1;
    for (unsigned i = 1; i < 16; ++i)
        if ((left = 2 * left - codes[i]) < 0)
            return false;
    offset[1] = 0;
    for (unsigned i = 1; i < 15; ++i)
        offset[i + 1] = (uint16_t)(offset[i] + codes[i]);
    for (unsigned i = 0; i < n; ++i)
        if (lengths[i])
            symbols[offset[lengths[i]]++] = (uint16_t)i;
    return true;
}

static void expect_symbol(struct inflate *z, uint8_t state, uint8_t tree)
{
    z->state = state;
    z->need = 0;
    z->tree = tree;
}

/* After a code length: another one, or the first symbol */
static bool next_length(struct inflate *z)
{
    if (z->filled < z->all_codes) {
        expect_symbol(z, LENGTHS, 0);
        return true;
    }
    expect_symbol(z, SYMBOL, 0);
    return z->lengths[256] && build(z, 0, z->lengths, z->literal_codes) &&
           build(z, 1, z->lengths + z->literal_codes, z->all_codes - z->literal_codes);
}

static void end_block(struct inflate *z)
{
    expect(z, z->last ? FINISHED : BLOCK, 3);
}

/* A number or a symbol is complete */
static bool step(struct inflate *z, uint32_t v)
{
    static const uint8_t order[19] = { 16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2,
                                       14, 1, 15 };
    static const uint16_t length_base[29] = { 3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27,
                                              31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195,
                                              227, 258 };
    static const uint8_t length_bits[29] = { 0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3,
                                             3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0 };
    static const uint16_t distance_base[30] = { 1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97,
                                                129, 193, 257, 385, 513, 769, 1025, 1537, 2049,
                                                3073, 4097, 6145, 8193, 12289, 16385, 24577 };
    switch (z->state) {
    case BLOCK:
        z->last = v & 1u;
        if (v >> 1 == 0) {
            z->state = STORED_LENGTH;
            z->count = 4;
        } else if (v >> 1 == 1) {
            memset(z->lengths, 8, 144);
            memset(z->lengths + 144, 9, 112);
            memset(z->lengths + 256, 7, 24);
            memset(z->lengths + 280, 8, 8);
            memset(z->lengths + 288, 5, 32);
            build(z, 0, z->lengths, 288);
            build(z, 1, z->lengths + 288, 32);
            expect_symbol(z, SYMBOL, 0);
        } else if (v >> 1 == 2) {
            expect(z, COUNTS, 14);
        } else {
            return false;
        }
        return true;
    case COUNTS:
        z->literal_codes = (v & 31u) + 257u;
        z->all_codes = z->literal_codes + (v >> 5 & 31u) + 1u;
        z->count = (v >> 10) + 4u;
        z->filled = 0;
        memset(z->lengths, 0, 19);
        expect(z, CODE_LENGTHS, 3);
        return z->literal_codes <= 286;
    case CODE_LENGTHS:
        z->lengths[order[z->filled++]] = (uint8_t)v;
        if (z->filled < z->count)
            return true;
        z->filled = 0;
        expect_symbol(z, LENGTHS, 0);
        return build(z, 0, z->lengths, 19);
    case LENGTHS:
        if (v < 16) {
            z->lengths[z->filled++] = (uint8_t)v;
            return next_length(z);
        }
        if (v == 16 && !z->filled)
            return false;
        z->repeated = v == 16 ? z->lengths[z->filled - 1u] : 0;
        z->repeat = v == 18 ? 11 : 3;
        expect(z, REPEAT, v == 16 ? 2 : v == 17 ? 3 : 7);
        return true;
    case REPEAT:
        v += z->repeat;
        if (z->filled + v > z->all_codes)
            return false;
        memset(z->lengths + z->filled, z->repeated, v);
        z->filled += v;
        return next_length(z);
    case SYMBOL:
        if (v < 256)
            return put(z, (uint8_t)v);
        if (v == 256) {
            end_block(z);
            return true;
        }
        v -= 257;
        if (v >= 29)
            return false;
        z->copy = length_base[v];
        if (length_bits[v])
            expect(z, LENGTH_EXTRA, length_bits[v]);
        else
            expect_symbol(z, DISTANCE, 1);
        return true;
    case LENGTH_EXTRA:
        z->copy += v;
        expect_symbol(z, DISTANCE, 1);
        return true;
    case DISTANCE:
        if (v >= 30)
            return false;
        z->distance = distance_base[v];
        if (v >= 4) {
            expect(z, DISTANCE_EXTRA, (uint8_t)(v / 2u - 1u));
            return true;
        }
        break;
    default:                            /* DISTANCE_EXTRA */
        z->distance += v;
        break;
    }
    expect_symbol(z, SYMBOL, 0);
    return copy(z);
}

static bool take_bit(struct inflate *z, uint32_t bit)
{
    uint32_t v;
    if (z->need) {
        z->value |= bit << z->have;
        if (++z->have < z->need)
            return true;
        v = z->value;
        z->value = 0;
        z->have = 0;
    } else {
        const uint32_t n = z->codes[z->tree][++z->length];
        z->code |= bit;
        if (z->code >= z->first + n) {
            z->index += n;
            z->first = (z->first + n) << 1;
            z->code <<= 1;
            return z->length < 15;
        }
        v = (z->tree ? z->distances : z->literals)[z->index + z->code - z->first];
        z->code = z->first = z->index = 0;
        z->length = 0;
    }
    return step(z, v);
}

/* The next part of the gzip header, or the data */
static void next_part(struct inflate *z)
{
    static const struct { uint8_t flag, state, count; } part[] = {
        { HAS_EXTRA, EXTRA_LENGTH, 2 }, { HAS_NAME, NAME, 0 }, { HAS_COMMENT, COMMENT, 0 },
        { HAS_CRC, HEAD_CRC, 2 }
    };
    z->value = 0;
    for (unsigned i = 0; i < 4; ++i)
        if (z->flags & part[i].flag) {
            z->flags &= (uint8_t)~part[i].flag;
            z->state = part[i].state;
            z->count = part[i].count;
            return;
        }
    expect(z, BLOCK, 3);
}

int inflate_feed(struct inflate *z, const uint8_t *data, uint32_t len)
{
    static const uint8_t magic[3] = { 0x1F, 0x8B, 8 };
    while (len && z->state != FINISHED) {
        const uint8_t c = *data++;
        --len;
        switch (z->state) {
        case HEAD:
            if (z->count < 3 && c != magic[z->count])
                return -1;
            if (z->count == 3)
                z->flags = c;
            if (++z->count == 10)
                next_part(z);
            break;
        case ZLIB_HEAD:
            /* The method and the window; a dictionary is not used */
            if (z->count ? c & 0x20u || (z->value << 8 | c) % 31u : (c & 15u) != 8)
                return -1;
            z->value = c;
            if (++z->count == 2) {
                z->value = 0;
                expect(z, BLOCK, 3);
            }
            break;
        case EXTRA_LENGTH:
            z->value = z->value >> 8 | (uint32_t)c << 8;
            if (--z->count)
                break;
            z->count = z->value;
            z->state = EXTRA;
            if (!z->count)
                next_part(z);
            break;
        case EXTRA:
        case HEAD_CRC:
            if (!--z->count)
                next_part(z);
            break;
        case NAME:
        case COMMENT:
            if (!c)
                next_part(z);
            break;
        case STORED_LENGTH:
            z->value = z->value >> 8 | (uint32_t)c << 24;
            if (--z->count)
                break;
            z->count = z->value & 0xFFFFu;
            if ((z->count ^ 0xFFFFu) != z->value >> 16)
                return -1;
            z->value = 0;
            z->state = STORED;
            if (!z->count)
                end_block(z);
            break;
        case STORED:
            if (!put(z, c))
                return -1;
            if (!--z->count)
                end_block(z);
            break;
        default:
            /* The rest of the byte before a stored block is empty */
            for (unsigned i = 0; i < 8 && z->state >= BLOCK && z->state != FINISHED; ++i)
                if (!take_bit(z, c >> i & 1u))
                    return -1;
        }
    }
    if (!give(z))
        return -1;
    return z->state == FINISHED;
}
