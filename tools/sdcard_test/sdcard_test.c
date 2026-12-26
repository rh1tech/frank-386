/* Host test: drivers/sdcard/sdcard.c with a card made of C at the other end of
 * the SPI bus. Random reads, writes, pauses, resets of the device and errors
 * of the card; what is read must be what is there.
 *   tools/sdcard_test/run.sh [steps] [seed] */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "stub.h"
#include "ff.h"
#include "diskio.h"
#include "sdcard.h"

#define SECTORS 4096u
static uint8_t card[SECTORS][512], shadow[SECTORS][512];
static uint32_t seed;
static uint32_t rnd(void) { seed ^= seed << 13; seed ^= seed >> 17; seed ^= seed << 5; return seed; }
static uint32_t below(uint32_t n) { return rnd() % n; }

uint64_t now_us;
void *dos_api_memcpy(void *d, const void *s, size_t n) { return memcpy(d, s, n); }

/* ---- the card ---- */
static bool low, idle = true, app, blocks = true;       /* blocks: SDHC, else byte addresses */
static uint8_t queue[1024];             /* to the host */
static unsigned q_len, q_at;
static uint8_t frame[6];
static unsigned f_len;
static bool reading;                    /* CMD18 */
static uint32_t block;
static int writing;                     /* 1 one block, 2 several; -1: none is expected */
static unsigned w_len, w_at;
static uint8_t w_data[515];
static bool deaf;                       /* no CMD0 during a read */
static unsigned breaks;                 /* a bad token now and then: 1 in so many */
static unsigned long commands, bad_tokens, stops, resets;

static void answer(uint8_t v) { assert(q_len < sizeof(queue)); queue[q_len++] = v; }
static void data(const uint8_t *p, unsigned n)
{
    for (unsigned k = below(4); k--;) answer(0xFF);
    if (breaks && !below(breaks)) { answer(0x08); ++bad_tokens; reading = false; return; }   /* out of range, or an ECC error */
    answer(0xFE);
    for (unsigned k = 0; k < n; ++k) answer(p[k]);
    answer(0x12); answer(0x34);
}
static uint32_t block_of(uint32_t argument)
{
    if (blocks) return argument;
    assert(!(argument & 511u));
    return argument / 512u;
}
static void command(void)
{
    const uint8_t c = frame[0] & 0x3F;
    const uint32_t a = (uint32_t)frame[1] << 24 | frame[2] << 16 | frame[3] << 8 | frame[4];
    const bool was_app = app;
    app = false;
    ++commands;
    if (reading && c == 0 && deaf) return;      /* the host must stop the read first */
    if (reading && c != 12 && c != 0) { fprintf(stderr, "CMD%u during a read\n", c); abort(); }
    q_len = q_at = 0;
    answer(0xFF);
    switch (c) {
        case 0: idle = true; reading = false; writing = 0; answer(1); return;
        case 8: answer(1); answer(0); answer(0); answer(1); answer(0xAA); return;
        case 55: app = true; answer(idle); return;
        case 41: assert(was_app); if (!below(3)) idle = false; answer(idle); return;
        case 58: answer(0); answer(blocks ? 0xC0 : 0x80); answer(0xFF); answer(0x80); answer(0); return;
        case 12:                        /* (one byte more, and the card is busy) */
            answer(below(256) | 0x80); answer(0);
            for (unsigned k = below(5); k--;) answer(0);
            if (reading) ++stops;
            reading = false;
            return;
        case 23: assert(was_app); answer(0); return;
        case 17: case 18: block = block_of(a); if (block >= SECTORS) { answer(0x40); return; }
            answer(0);
            if (c == 18) reading = true;
            data(card[block++], 512);
            return;
        case 24: case 25: block = block_of(a); assert(block < SECTORS); answer(0); writing = c == 24 ? 1 : 2; w_len = 0; return;
        default: fprintf(stderr, "CMD%u?\n", c); abort();
    }
}
static uint8_t exchange(uint8_t in)
{
    if (!low) return 0xFF;
    uint8_t out = 0xFF;
    if (q_at < q_len) out = queue[q_at++];
    else if (reading) {                 /* the next sector is on its way at once */
        q_len = q_at = 0;
        if (block < SECTORS) data(card[block++], 512); else { answer(0x08); reading = false; }
        out = queue[q_at++];
    }
    if (writing && !f_len && q_at >= q_len) {
        if (w_len) {
            w_data[w_at++] = in;
            if (w_at < 514) return out;
            memcpy(card[block], w_data, 512);
            block++;
            q_len = q_at = 0; answer(0x05);
            for (unsigned k = below(6); k--;) answer(0);        /* busy */
            w_len = 0;
            if (writing == 1) writing = 0;
            return out;
        }
        if (in == (writing == 1 ? 0xFE : 0xFC)) { w_len = 1; w_at = 0; return out; }
        if (writing == 2 && in == 0xFD) { writing = 0; q_len = q_at = 0; answer(0xFF); answer(0); return out; }
    }
    if (f_len || (in & 0xC0) == 0x40) {
        frame[f_len++] = in;
        if (f_len == 6) { f_len = 0; command(); }
    }
    return out;
}
void gpio_put(unsigned pin, int v)
{
    (void)pin;
    if (low && v) { q_len = q_at = 0; f_len = 0; }
    low = !v;
}
int spi_write_read_blocking(void *bus, const uint8_t *out, uint8_t *in, size_t n)
{
    (void)bus;
    for (size_t k = 0; k < n; ++k) { now_us += 1; in[k] = exchange(out[k]); }
    return (int)n;
}
int spi_read_blocking(void *bus, uint8_t with, uint8_t *in, size_t n)
{
    (void)bus;
    for (size_t k = 0; k < n; ++k) in[k] = exchange(with);
    now_us += n / 4;
    return (int)n;
}
int spi_write_blocking(void *bus, const uint8_t *out, size_t n)
{
    (void)bus;
    for (size_t k = 0; k < n; ++k) exchange(out[k]);
    now_us += n / 4;
    return (int)n;
}

int main(int argc, char **argv)
{
    const unsigned steps = argc > 1 ? strtoul(argv[1], NULL, 0) : 200000;
    static uint8_t buffer[64 * 512 + 8];
    unsigned long sectors = 0, reads = 0;
    uint32_t at = 0;
    seed = argc > 2 ? strtoul(argv[2], NULL, 0) * 2654435761u | 1u : 1u;
    for (unsigned k = 0; k < sizeof(card); ++k) ((uint8_t *)card)[k] = (uint8_t)(rnd() >> 8);
    memcpy(shadow, card, sizeof(card));
    for (unsigned k = 0; k < 3 && disk_initialize(0); ++k) {}
    for (unsigned step = 0; step < steps; ++step) {
        unsigned n = below(3) ? 1 : 1 + below(64);
        if (!below(5)) at = below(SECTORS);
        if (at + n > SECTORS) at = SECTORS - n;
        breaks = step / 20000 % 2 ? 40 : 0;
        switch (below(40)) {
            case 0:
                for (unsigned k = 0; k < n * 512u; ++k) buffer[k] = (uint8_t)rnd();
                assert(disk_write(0, buffer, at, n) == RES_OK);
                memcpy(shadow[at], buffer, n * 512u);
                break;
            case 1: assert(disk_ioctl(0, CTRL_SYNC, NULL) == RES_OK); break;
            case 2:
                now_us += below(200000);
                sdcard_idle();
                break;
            case 3:                     /* the device starts again, the card does not */
                if (below(20)) break;
                ++resets;
                blocks = rnd() & 1;
                deaf = rnd() & 1;
                breaks = 0;
                { unsigned tries = 0; while (disk_initialize(0)) assert(++tries < 4); }
                break;
            default: {
                memset(buffer, 0xA5, sizeof(buffer));
                const DRESULT r = disk_read(0, buffer, at, n);
                ++reads;
                sectors += n;
                if (r == RES_OK ? memcmp(buffer, shadow[at], n * 512u) : !breaks) { printf("step %u: sector %u, %u: result %d\n", step, at, n, r); return 1; }
                assert(buffer[n * 512u] == 0xA5);
                at += n;
            }
        }
    }
    printf("sdcard: %lu reads, %lu sectors, %lu commands, %lu stopped, %lu errors of the card, %lu resets: OK\n", reads, sectors,
           commands, stops, bad_tokens, resets);
    return 0;
}
