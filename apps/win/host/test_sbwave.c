/*
 * test_sbwave.c - SBWAVE.DLL (apps/windll/sbwave) on a model of the
 * emulator's SB16 and 8237 as far as it uses them (src/sb16.c,
 * src/i8257.c): the DMA reads a byte when it plays, whether the player asks
 * or not, auto-init goes round the ring again and again, a block's end sets
 * the interrupt's status, two of them nobody asked about set it once.
 * Streams of blocks of several sizes, 8 and 16 bits, the player asking at
 * several paces, must come out whole, without a pause between the blocks;
 * with the player away for longer than there is in the ring, what comes
 * after must be whole too, silence before it.
 *
 * Copyright (c) 2026 murm386 contributors. MIT License.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include "windows.h"
#include "windll.h"
#include "wave_driver.h"

const win_dll_ne *__win_dll_ne;

/* ---------------------------------------------------------------- the model */
static uint8_t mem[0x20000];            /* low memory at linear 0x30000 */
#define LIN 0x30000u
static unsigned low_at;                 /* where the block is given */
void *dos_alloc_low(size_t n) { return n <= 16384u ? mem + low_at : NULL; }
void dos_free_low(void *p) { (void)p; }
uint32_t dos_ptr_linear(const void *p) { return LIN + (uint32_t)((const uint8_t *)p - mem); }
uint32_t sound_hw_mask(void) { return 1u << 2; }

static unsigned base8, cnt8, base16, cnt16, ff8, ff16, mixidx, masked;
static unsigned pos;                    /* bytes into the transfer region */
static int dsp_on, autoinit, bits16, irqbits;
static unsigned block, till;
static uint8_t cmdbuf[8];
static int need, ncmd;
static uint8_t out[1 << 20];
static unsigned nout, rate, frame;

DWORD WINAPI GetTickCount(void) { return 5000u + (DWORD)((uint64_t)nout * 1000u / (rate * frame)); }

static uint32_t region(void) { return bits16 ? (base16 << 1) - LIN : base8 - LIN; }
static unsigned len(void) { return bits16 ? (cnt16 + 1) * 2 : cnt8 + 1; }

static void play(unsigned n)
{
    if (dsp_on && ((LIN + region()) ^ (LIN + region() + len() - 1)) >> 16) {
        printf("DMA across 64K\n");
        exit(1);
    }
    for (unsigned i = 0; i < n; i++) {
        if (!dsp_on || (masked & (bits16 ? 2 : 1))) {
            out[nout++] = 0xee;                     /* nothing to play */
            continue;
        }
        out[nout++] = mem[region() + pos];
        pos = (pos + 1) % len();
        if (!--till) {
            irqbits |= bits16 ? 2 : 1;
            if (autoinit) till = block;
            else dsp_on = 0;
        }
    }
}

static void dsp_cmd(void)
{
    uint8_t c = cmdbuf[0];
    if (c == 0xc6 || c == 0xb6 || c == 0xc0 || c == 0xb0) {
        bits16 = c < 0xc0;
        autoinit = (c >> 2) & 1;
        block = (cmdbuf[2] | cmdbuf[3] << 8) + 1;
        block <<= bits16;
        till = block;
        dsp_on = 1;
    } else if (c == 0xd9 || c == 0xda) autoinit = 0;
    else if (c == 0xd0 || c == 0xd5) dsp_on = 0;
    else if (c == 0xd4 || c == 0xd6) dsp_on = 1;
}

/* the count: transfers still to go, less one; its low byte first */
static uint8_t count(unsigned *ff, unsigned unit)
{
    unsigned left = (len() - pos) / unit - 1, v = *ff ? left >> 8 : left;
    *ff ^= 1;
    return (uint8_t)v;
}

uint8_t inp(uint16_t p)
{
    switch (p) {
    case 0x03: return count(&ff8, 1);
    case 0xc6: return count(&ff16, 2);
    case 0x22c: return 0;
    case 0x22e: { uint8_t r = irqbits & 1 ? 0x80 : 0x80; irqbits &= ~1; return r; }
    case 0x22f: irqbits &= ~2; return 0x80;
    case 0x22a: return 0xaa;
    case 0x225: return mixidx == 0x82 ? (uint8_t)irqbits : 0;
    }
    return 0;
}

void outp(uint16_t p, uint8_t v)
{
    switch (p) {
    case 0x22c:
        if (!need) {
            ncmd = 0;
            need = v == 0x41 ? 3 : (v == 0xc6 || v == 0xb6 || v == 0xc0 || v == 0xb0) ? 4 : 1;
        }
        cmdbuf[ncmd++] = v;
        if (ncmd == need) { if (cmdbuf[0] != 0x41) dsp_cmd(); need = 0; }
        break;
    case 0x224: mixidx = v; break;
    case 0x226: if (v & 1) dsp_on = 0; break;
    case 0x0a: if ((v & 3) == 1) { masked = v & 4 ? masked | 1 : masked & ~1u; } break;
    case 0xd4: if ((v & 3) == 1) { masked = v & 4 ? masked | 2 : masked & ~2u; } break;
    case 0x0c: ff8 = 0; break;
    case 0xd8: ff16 = 0; break;
    case 0x02: base8 = ff8 ? (base8 & 0xff) | v << 8 : (base8 & ~0xffu) | v; ff8 ^= 1; if (!ff8) pos = 0; break;
    case 0x83: base8 = (base8 & 0xffff) | (unsigned)v << 16; break;
    case 0x03: cnt8 = ff8 ? (cnt8 & 0xff) | v << 8 : (cnt8 & ~0xffu) | v; ff8 ^= 1; break;
    case 0xc4: base16 = ff16 ? (base16 & 0xff) | v << 8 : (base16 & ~0xffu) | v; ff16 ^= 1; if (!ff16) pos = 0; break;
    case 0x8b: base16 = (base16 & 0xffff) | (unsigned)v << 15; break;
    case 0xc6: cnt16 = ff16 ? (cnt16 & 0xff) | v << 8 : (cnt16 & ~0xffu) | v; ff16 ^= 1; break;
    }
}

/* ---------------------------------------------------------------- the test */

const win_dll_info *sbwave_WinDllInit(void);

static uint8_t src[200000];

static const win_wave_driver *driver(void)
{
    const win_dll_info *info = sbwave_WinDllInit();
    for (unsigned i = 0; i < info->export_count; i++)
        if (!strcmp(info->exports[i].name, "WinWaveDriver"))
            return ((const win_wave_driver *(*)(void))info->exports[i].native)();
    return NULL;
}

static void samples(unsigned total, int bits)
{
    for (unsigned i = 0; i < total; i++)
        src[i] = (uint8_t)(bits == 16 ? (i & 1 ? 0x12 : 1 + (i * 7) % 250) : 1 + (i * 13) % 100);
}

/* blocks of sizes from sz[], the player polling every poll bytes of play;
 * from the away-th sample on it is away once for gap bytes */
static int run(const unsigned *sz, int nsz, unsigned total, unsigned poll, int bits, unsigned hz,
               int ch, unsigned away, unsigned gap)
{
    const win_wave_driver *d = driver();
    rate = hz;
    frame = (unsigned)(bits / 8 * ch);
    nout = 0;
    samples(total, bits);
    if (!d->open()) {
        printf("not opened\n");
        return 0;
    }
    unsigned sent = 0, k = 0, done = 0, nblocks = 0, steps = 0, back = 0, sent_then = 0;
    int refused = 0;
    while ((done < nblocks || sent < total) && steps++ < 100000) {
        done += (unsigned)d->finished();
        while (sent < total && d->room() > 0) {
            unsigned n = sz[k++ % nsz];
            if (n > total - sent) n = total - sent;
            if (!d->submit(src + sent, n, hz, (unsigned)bits, (unsigned)ch)) { refused = 1; break; }
            sent += n;
            nblocks++;
        }
        if (gap && sent >= away) {
            play(gap);
            gap = 0;
            back = nout;
            sent_then = sent;
            continue;
        }
        play(poll);
    }
    play(8192);
    d->close();
    /* silence/nothing, then the samples whole, then silence */
    unsigned i = 0, q = bits == 16 ? 0 : 0x80;
    while (i < nout && (out[i] == 0xee || out[i] == q)) i++;
    int ok = nout - i >= total && !memcmp(out + i, src, total);
    if (!ok && back) {
        /* or away for too long: as soon as it is back silence and all of the rest */
        i = back;
        while (i < nout && out[i] == q) i++;
        ok = i - back <= 128u && nout - i >= total - sent_then &&
             !memcmp(out + i, src + sent_then, total - sent_then);
        for (i += total - sent_then; ok && i < nout; i++)
            ok = out[i] == q || out[i] == 0xee;
        printf("  late:");
    }
    ok = ok && !refused && done == nblocks;
    printf("%d Hz %d bits x %d, blocks %u done %u, out %u: %s\n", (int)hz, bits, ch, nblocks, done,
           nout, ok ? "whole" : "NOT WHOLE");
    return ok;
}

int main(void)
{
    static const unsigned a[] = { 4096 }, b[] = { 1500, 700, 4096, 333, 2000 }, c[] = { 1024 },
                          e[] = { 1500, 700, 4096, 332, 2000 };
    int ok = 1;
    /* the block in one 64K of memory, over two of them */
    static const unsigned places[] = { 0x1230, 0xc000, 0xd230, 0xf010 };
    for (unsigned i = 0; i < 4; i++) {
        low_at = places[i];
        ok &= run(a, 1, 50000, 512, 8, 22050, 1, 0, 0);
        ok &= run(b, 5, 50000, 300, 8, 11025, 1, 0, 0);
        ok &= run(c, 1, 30000, 200, 8, 22050, 1, 0, 0);
        ok &= run(a, 1, 60000, 512, 16, 44100, 2, 0, 0);
        ok &= run(e, 5, 50000, 300, 16, 22050, 1, 0, 0);
        ok &= run(c, 1, 40000, 100, 16, 22050, 2, 0, 0);
        for (unsigned gap = 1000; gap < 60000; gap += 1337) {
            ok &= run(a, 1, 60000, 256, 8, 22050, 1, 20000, gap);
            ok &= run(a, 1, 60000, 1024, 16, 44100, 2, 20000, gap & ~3u);
        }
    }
    /* paused for a minute, then on where it was */
    low_at = places[0];
    const win_wave_driver *d = driver();
    rate = 22050; frame = 1; nout = 0;
    samples(16384, 8);
    ok &= d->open();
    for (unsigned i = 0; i < 4; i++)
        ok &= d->submit(src + i * 4096, 4096, 22050, 8, 1);
    play(5000);
    int n = d->finished();
    d->pause(1);
    d->pause(1);
    const unsigned from = nout;
    play(500000);
    d->pause(0);
    play(4000);
    n += d->finished();
    ok &= n == 2 && !memcmp(out + from + 500000, src + 5000, 4000);
    printf("paused: played %d\n", n);
    d->close();
    printf(ok ? "sbwave: PASS\n" : "sbwave: FAIL\n");
    return !ok;
}
