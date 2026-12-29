/*
 * sounds.c - Windows 3.1's four sounds for where their files are not:
 * ding.wav, chord.wav, chimes.wav and tada.wav, WINN's own of the same
 * kind (a bell, a struck chord, three bells, a fanfare), made as they are
 * wanted. A file of the name in the Windows directory goes first (snd.c).
 *
 * A note is its timbre's partials, each a decaying oscillator.
 *
 * Copyright (c) 2026 murm386 contributors. MIT License.
 */
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "windows.h"

#define RATE     22050u         /* 8 bits, mono */
#define PARTIALS 6u
#define NOTES    8u

typedef struct {
    uint8_t attack;                                             /* ms */
    struct { uint8_t ratio, level, decay; } part[PARTIALS];     /* 16ths of the note's, 0: no more */
} timbre;
typedef struct { uint16_t at, length, hz, decay; uint8_t level, timbre; } note;     /* ms, Hz */
typedef struct { const char *name; uint16_t length; note notes[NOTES]; } sound;

enum { BELL, STRUCK, BRASS };
static const timbre timbres[] = {
    { 1, { { 16, 16, 16 }, { 32, 6, 9 }, { 48, 3, 5 }, { 67, 2, 3 } } },
    { 3, { { 16, 16, 16 }, { 32, 9, 11 }, { 48, 5, 8 }, { 64, 3, 6 }, { 80, 2, 4 } } },
    { 18, { { 16, 12, 16 }, { 32, 16, 16 }, { 48, 11, 14 }, { 64, 7, 12 }, { 80, 4, 10 }, { 96, 2, 8 } } },
};
static const sound sounds[] = {
    { "ding.wav", 650, { { 0, 650, 1319, 150, 80, BELL } } },
    { "chord.wav", 1100, { { 0, 1100, 131, 330, 20, STRUCK }, { 0, 1100, 196, 310, 16, STRUCK },
                           { 0, 1100, 262, 290, 15, STRUCK }, { 0, 1100, 330, 270, 13, STRUCK },
                           { 0, 1100, 392, 250, 11, STRUCK } } },
    { "chimes.wav", 1250, { { 0, 1250, 1319, 230, 48, BELL }, { 200, 1050, 1047, 250, 48, BELL },
                            { 400, 850, 784, 300, 52, BELL } } },
    { "tada.wav", 1050, { { 0, 105, 392, 900, 16, BRASS }, { 0, 105, 494, 900, 14, BRASS },
                          { 0, 105, 587, 900, 14, BRASS },
                          { 140, 910, 392, 420, 15, BRASS }, { 140, 910, 494, 420, 13, BRASS },
                          { 140, 910, 587, 420, 13, BRASS }, { 140, 910, 784, 420, 12, BRASS } } },
};

typedef struct {
    uint32_t from, to, rise;                    /* samples */
    unsigned count;
    struct { int32_t x, y, f, fall; } part[PARTIALS];
} voice;

/* A partial goes round: x -= f y, y += f x, f the angle of a sample as
 * 2 sin(half of it) of 2 to the 15th; every TURN samples both are fall
 * smaller. */
#define TURN 32u

static void start(voice *v, const note *n)
{
    const timbre *const t = &timbres[n->timbre];
    v->from = n->at * RATE / 1000u;
    v->to = v->from + n->length * RATE / 1000u;
    v->rise = t->attack * RATE / 1000u;
    v->count = 0;
    for (unsigned i = 0; i < PARTIALS && t->part[i].ratio; i++) {
        /* half the angle, pi hz / RATE of 2 to the 15th (hz: below 6 kHz) */
        const int32_t half = (int32_t)((uint32_t)n->hz * t->part[i].ratio * 598u >> 11);
        const int32_t square = half * half >> 15;
        v->part[i].f = 2 * half - (2 * half * (square / 6 - (square * square >> 15) / 120) >> 15);
        v->part[i].fall = (int32_t)(32768u - 32768u * TURN /
                                    (n->decay * t->part[i].decay * (RATE / 100u) / 160u));
        v->part[i].x = (int32_t)n->level * t->part[i].level << 4;
        v->part[i].y = 0;
        v->count++;
    }
}

static int32_t next(voice *v, uint32_t at)
{
    int32_t sum = 0;
    if (at < v->from || at >= v->to)
        return 0;
    const uint32_t in = at - v->from, left = v->to - at, end = 25u * RATE / 1000u;
    for (unsigned i = 0; i < v->count; i++) {
        int32_t x = v->part[i].x, y = v->part[i].y;
        const int32_t f = v->part[i].f;
        x -= f * y >> 15;
        y += f * x >> 15;
        if (in % TURN == TURN - 1u) {
            x = x * v->part[i].fall >> 15;
            y = y * v->part[i].fall >> 15;
        }
        v->part[i].x = x;
        v->part[i].y = y;
        sum += y;
    }
    if (in < v->rise)
        sum = sum * (int32_t)in / (int32_t)v->rise;
    if (left < end)
        sum = sum * (int32_t)left / (int32_t)end;
    return sum;
}

static void put32(uint8_t *p, uint32_t v)
{
    for (unsigned i = 0; i < 4u; i++)
        p[i] = (uint8_t)(v >> (8u * i));
}

/* the sound of a file's name as a RIFF WAVE image, malloc'ed; NULL: none */
uint8_t *winn_sound_made(const char *name, uint32_t *bytes)
{
    const char *base = name;
    for (const char *p = name; *p; p++)
        if (*p == '\\' || *p == '/' || *p == ':')
            base = p + 1;
    const sound *s = NULL;
    for (unsigned i = 0; i < sizeof(sounds) / sizeof(sounds[0]); i++)
        if (!lstrcmpi(base, sounds[i].name))
            s = &sounds[i];
    if (!s)
        return NULL;
    const uint32_t n = (s->length * RATE / 1000u) & ~1u;
    uint8_t *const image = (uint8_t *)malloc(44u + n);
    voice *const v = (voice *)malloc(NOTES * sizeof(voice));
    if (!image || !v) {
        free(image);
        free(v);
        return NULL;
    }
    static const uint8_t head[44] = "RIFF....WAVEfmt \20\0\0\0\1\0\1\0........\1\0\10\0data";
    memcpy(image, head, sizeof(head));
    put32(image + 4, 36u + n);
    put32(image + 24, RATE);
    put32(image + 28, RATE);
    put32(image + 40, n);
    unsigned count = 0;
    while (count < NOTES && s->notes[count].hz) {
        start(&v[count], &s->notes[count]);
        count++;
    }
    for (uint32_t at = 0; at < n; at++) {
        int32_t sum = 0;
        for (unsigned i = 0; i < count; i++)
            sum += next(&v[i], at);
        sum = (sum + 128) >> 8;
        image[44u + at] = (uint8_t)(sum < -128 ? 0 : sum > 127 ? 255 : sum + 128);
    }
    free(v);
    *bytes = 44u + n;
    return image;
}
