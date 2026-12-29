/* Host test: drivers/sdcard/sdcard.c with a card made of C at the other end of
 * the SPI bus. Random reads, writes, pauses, resets of the device, changes of
 * its clock, errors of the card, and a bus that goes wrong above some clock;
 * what is read must be what is there, and what was written.
 *   tools/sdcard_test/run.sh [steps] [seed] */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "stub.h"
#include "hardware/pio.h"
#include "hardware/dma.h"
#include "ff.h"
#include "diskio.h"
#include "sdcard.h"

#define SECTORS 16384u
static uint8_t card[SECTORS][512], shadow[SECTORS][512];
static uint32_t seed;
static uint32_t rnd(void) { seed ^= seed << 13; seed ^= seed >> 17; seed ^= seed << 5; return seed; }
static uint32_t below(uint32_t n) { return rnd() % n; }

uint64_t now_us;
void *dos_api_memcpy(void *d, const void *s, size_t n) { return memcpy(d, s, n); }
void *dos_api_memcpy_block(void *d, const void *s, size_t n) { return memcpy(d, s, n); }

/* ---- the card ---- */
static bool low, idle = true, app, blocks = true;       /* blocks: SDHC, else byte addresses */
static uint8_t queue[1024];             /* to the host */
static unsigned q_len, q_at;
static uint8_t frame[6];
static unsigned f_len;
static bool reading;                    /* CMD18 */
static uint32_t block;
static int writing;                     /* 1 one block, 2 several; -1: none is expected */
static unsigned long begun;             /* flips, when the transfer began */
static unsigned w_len, w_at;
static uint8_t w_data[515];
static bool deaf;                       /* no CMD0 during a read */
static bool has_crc, has_high, can_high, lies, bad_high;    /* CMD59, CMD6, High Speed; its CRCs are wrong; High Speed does not work */
static bool fragile, stuck;             /* hangs above 33 MHz, until CMD0 */
static bool crc_on, high, switches;
static unsigned breaks;                 /* a bad token now and then: 1 in so many */
static unsigned long commands, bad_tokens, stops, resets;

/* ---- the bus ---- */
uint32_t sys_clock = 150000000;
static uint32_t wire_mhz = 100;         /* above this clock a bit goes wrong in 1 of so many bytes */
static unsigned wire_noise = 300;
static unsigned long flips, speeds[4];
#ifdef SDCARD_PIO
enum { PIO_BUS = 1 };
static float divider = 1;
static uint32_t bus_hz(void) { return (uint32_t)(sys_clock / (4 * divider)); }
#else
enum { PIO_BUS = 0 };
static uint32_t bus_hz(void) { return 24000000; }
#endif
static uint32_t plain_hz(void) { return PIO_BUS ? sys_clock / 16 : 24000000; }
static void dma_run(unsigned n);
static void set_sys(uint32_t mhz) { dma_run(600); sys_clock = mhz * 1000000u; }
static bool noisy(void) { return bus_hz() > wire_mhz * 1000000u || (high && bad_high); }
static uint8_t wire(uint8_t v, bool from_card)
{
    const bool never = high && bad_high && from_card;  /* what the card sends comes at another edge */
    if (!(never || bus_hz() > wire_mhz * 1000000u) || below(never ? 30 : wire_noise)) return v;
    ++flips;
    return v ^ 1u << below(8);
}
static uint16_t crc16(const uint8_t *p, unsigned n)     /* x^16 + x^12 + x^5 + 1 */
{
    unsigned crc = 0;
    while (n--) { crc ^= *p++ << 8; for (int k = 0; k < 8; ++k) crc = crc & 0x8000 ? crc << 1 ^ 0x1021 : crc << 1; }
    return (uint16_t)crc;
}
static uint8_t crc7(const uint8_t *p, unsigned n)       /* x^7 + x^3 + 1, bit by bit */
{
    unsigned crc = 0;
    for (; n--; ++p) for (int k = 7; k >= 0; --k) { const unsigned in = (*p >> k ^ crc >> 6) & 1; crc = (crc << 1 & 0x7F) ^ (in ? 9 : 0); }
    return (uint8_t)(crc << 1 | 1);
}

static void answer(uint8_t v) { assert(q_len < sizeof(queue)); queue[q_len++] = v; }
static void data(const uint8_t *p, unsigned n)
{
    for (unsigned k = below(4); k--;) answer(0xFF);
    if (breaks && !below(breaks)) { answer(0x08); ++bad_tokens; reading = false; return; }   /* out of range, or an ECC error */
    answer(0xFE);
    for (unsigned k = 0; k < n; ++k) answer(p[k]);
    const uint16_t crc = crc16(p, n) ^ (lies || !crc_on ? 0x1234 : 0);
    answer(crc >> 8); answer((uint8_t)crc);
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
    if (c == 0) stuck = false;
    if (stuck) return;
    app = false;
    ++commands;
    if (reading && c == 0 && deaf) return;      /* the host must stop the read first */
    if ((reading || writing) && c != 12 && c != 0) {
        /* (its end can be lost, and the bus is a good one since then) */
        if (!noisy() && flips == begun) { fprintf(stderr, "CMD%u during a transfer\n", c); abort(); }
        q_len = q_at = 0; answer(0xFF); answer(4);
        return;
    }
    q_len = q_at = 0;
    answer(0xFF);
    if (crc7(frame, 5) != frame[5]) {
        if (c == 0 || c == 8 || crc_on) { if (!noisy()) { fprintf(stderr, "CMD%u: CRC %02X\n", c, frame[5]); abort(); } answer(8 | idle); return; }
    }
    switch (c) {
        case 0: idle = true; reading = crc_on = high = switches = false; writing = 0; answer(1); return;
        case 59: if (!has_crc) { answer(4); return; } crc_on = a & 1; answer(0); return;
        case 6: {
            static uint8_t status[64];
            if (!has_high) { answer(4); return; }
            if (a == 0x80FFFFF0u) { high = false; answer(0); data(status, 64); return; }
            assert(a == 0x80FFFFF1u);
            memset(status, 0, sizeof(status));
            status[13] = can_high ? 3 : 1; status[16] = can_high ? 1 : 0xF;
            answer(0); data(status, 64);
            switches = can_high;        /* after the status */
            return;
        }
        case 9: {
            uint8_t csd[16] = { 0x40, [9] = SECTORS / 1024u - 1u };
            if (!blocks) { memset(csd, 0, sizeof(csd)); csd[5] = 9; csd[6] = (SECTORS / 4u - 1u) >> 10; csd[7] = (uint8_t)((SECTORS / 4u - 1u) >> 2); csd[8] = (uint8_t)((SECTORS / 4u - 1u) << 6); }
            answer(0); data(csd, 16);
            return;
        }
        case 8: answer(1); answer(0); answer(0); answer(1); answer(0xAA); return;
        case 55: app = true; answer(idle); return;
        case 41: assert(was_app); if (!below(3)) idle = false; answer(idle); return;
        case 58: answer(0); answer(blocks ? 0xC0 : 0x80); answer(0xFF); answer(0x80); answer(0); return;
        case 12:                        /* (one byte more, and the card is busy) */
            answer(below(256) | 0x80); answer(0);
            for (unsigned k = below(5); k--;) answer(0);
            if (reading) ++stops;
            reading = false;
            writing = 0;
            return;
        case 23: assert(was_app); answer(0); return;
        case 17: case 18: block = block_of(a); if (block >= SECTORS) { answer(0x40); return; }
            answer(0);
            if (c == 18) { reading = true; begun = flips; }
            data(card[block++], 512);
            return;
        case 24: case 25: block = block_of(a); assert(block < SECTORS); answer(0); writing = c == 24 ? 1 : 2; w_len = 0; begun = flips; return;
        default:                        /* (noise can be right by its CRC7) */
            if (!noisy()) { fprintf(stderr, "CMD%u?\n", c); abort(); }
            answer(4);
    }
}
static uint8_t card_byte(uint8_t in)
{
    uint8_t out = 0xFF;
    if (fragile && bus_hz() > 33000000u && sys_clock / 16 < bus_hz()) stuck = true;
    if (stuck) { q_len = q_at = 0; reading = false; writing = 0; }
    if (switches && q_at == q_len) { high = true; switches = false; }
    if (q_at < q_len) out = queue[q_at++];
    else if (reading) {                 /* the next sector is on its way at once */
        q_len = q_at = 0;
        if (block < SECTORS) data(card[block++], 512); else { answer(0x08); reading = false; }
        out = queue[q_at++];
    }
    if (writing && writing != 3 && !f_len && q_at >= q_len) {
        if (w_len) {
            w_data[w_at++] = in;
            if (w_at < 514) return out;
            w_len = 0;
            q_len = q_at = 0;
            if (crc_on && crc16(w_data, 512) != (w_data[512] << 8 | w_data[513])) {
                if (!noisy()) { fprintf(stderr, "a block with a wrong CRC\n"); abort(); }
                answer(0x0B);
                if (writing == 1) writing = 0;
                return out;
            }
            if (breaks && !below(breaks)) {     /* a write error: it takes no more until CMD12 */
                ++bad_tokens;
                answer(0x0D);
                writing = writing == 1 ? 0 : 3;
                return out;
            }
            memcpy(card[block], w_data, 512);
            block++;
            answer(0x05);
            for (unsigned k = below(6); k--;) answer(0);        /* busy */
            if (writing == 1) writing = 0;
            return out;
        }
        if (in == (writing == 1 ? 0xFE : 0xFC)) { w_len = 1; w_at = 0; return out; }
        if (writing == 2 && in == 0xFD && noisy() && !below(4)) { ++flips; return out; }  /* lost: it still waits for a block */
        if (writing == 2 && in == 0xFD) { writing = 0; q_len = q_at = 0; answer(0xFF); answer(0); return out; }
    }
    if (f_len || (in & 0xC0) == 0x40) {
        frame[f_len++] = in;
        if (f_len == 6) { f_len = 0; command(); }
    }
    return out;
}
static bool dma_works;                  /* the bus is the DMA's, but for this call */
static unsigned dma_left;
static uint8_t exchange(uint8_t in)
{
    assert(!dma_left || dma_works);
    static uint32_t ns;
    ns += 8000000000ull / bus_hz();
    now_us += ns / 1000u;
    ns %= 1000u;
    if (!low) return 0xFF;
    assert(bus_hz() <= (high ? 51000000u : plain_hz()));
    return wire(card_byte(wire(in, false)), true);
}
void gpio_put(unsigned pin, int v)
{
    (void)pin;
    assert(!dma_left);
    if (switches && low && v) { high = true; switches = false; }
    if (low && v) { q_len = q_at = 0; f_len = 0; w_len = 0; }
    low = !v;
}
int spi_write_read_blocking(void *bus, const uint8_t *out, uint8_t *in, size_t n)
{
    (void)bus;
    for (size_t k = 0; k < n; ++k) { now_us += below(2); in[k] = exchange(out[k]); }
    return (int)n;
}
int spi_write_blocking(void *bus, const uint8_t *out, size_t n)
{
    (void)bus;
    for (size_t k = 0; k < n; ++k) exchange(out[k]);
    return (int)n;
}
#ifdef SDCARD_PIO
/* 4 bytes each way, and the PIO waits when no answer has room. What says that
 * there is room, or an answer, is followed by the byte at the next call. */
pio_hw_t pio_regs;
static uint8_t tx[4], rx[4];
static unsigned tx_n, rx_n;
static bool writes, takes;
static void settle(void)
{
    if (writes) { assert(tx_n < 4); tx[tx_n++] = (uint8_t)pio_regs.txf[2]; }
    if (takes) memmove(rx, rx + 1, --rx_n);
    writes = takes = false;
    while (tx_n && rx_n < 4 && below(4)) { rx[rx_n++] = exchange(tx[0]); memmove(tx, tx + 1, --tx_n); }
}
bool pio_sm_is_tx_fifo_full(PIO pio, uint sm) { assert(pio == &pio_regs && sm == 2); settle(); return !(writes = tx_n < 4 && below(8)); }
bool pio_sm_is_rx_fifo_empty(PIO pio, uint sm)
{
    assert(pio == &pio_regs && sm == 2);
    settle();
    if ((takes = rx_n && below(8))) pio_regs.rxf[2] = 0xEEEEEE00u | rx[0];
    return !takes;
}
void pio_sm_set_clkdiv(PIO pio, uint sm, float div)
{
    assert(pio == &pio_regs && sm == 2 && !tx_n && !writes && div >= 1 && div * 2 == (int)(div * 2));
    divider = div;
}
#else
int spi_read_blocking(void *bus, uint8_t with, uint8_t *in, size_t n)
{
    (void)bus;
    for (size_t k = 0; k < n; ++k) in[k] = exchange(with);
    return (int)n;
}
#endif

/* ---- the DMA: a channel that writes to the bus, one that reads ---- */
spi_hw_t spi_regs;
static uint32_t dma_claimed = 0x1Bu;
static dma_channel_hw_t dma_regs[NUM_DMA_CHANNELS];
static int dma_rx = -1, dma_tx = -1;
static uint8_t *dma_to;
static unsigned dma_unseen;             /* the last bytes that it took are not in memory yet */
static unsigned long dma_sectors, dma_hangs;
static bool dma_hung;                   /* somebody else took the bus away */
bool dma_channel_is_claimed(uint ch) { return dma_claimed >> ch & 1; }
void dma_channel_claim(uint ch) { assert(!dma_channel_is_claimed(ch)); dma_claimed |= 1u << ch; }
void dma_channel_configure(uint ch, const dma_channel_config *c, volatile void *to, const volatile void *from, uint count, bool start)
{
    assert(dma_channel_is_claimed(ch) && start && !c->read_up && !dma_left && count == 514 && low);
    if (c->write_up) {
        assert(c->dreq == 2);
        dma_rx = (int)ch; dma_to = (uint8_t *)to;
        memset(dma_to, 0x5A, count);
    } else {
        assert(c->dreq == 1 && dma_rx >= 0 && dma_rx != (int)ch && *(const volatile uint8_t *)from == 0xFF);
        dma_tx = (int)ch;
        dma_left = count; dma_unseen = 0; ++dma_sectors;
        if (!below(20000)) { dma_hung = true; ++dma_hangs; }
    }
    dma_regs[ch].transfer_count = count;
}
static uint8_t dma_late[4];
static void dma_run(unsigned n)
{
    dma_works = true;
    for (; n-- && dma_left && !dma_hung; --dma_left) {
        const uint8_t v = exchange(0xFF);
        if (dma_unseen == 4) { dma_to[514 - dma_left - 4] = dma_late[0]; memmove(dma_late, dma_late + 1, 3); --dma_unseen; }
        dma_late[dma_unseen++] = v;
    }
    dma_works = false;
    if (!dma_left) for (unsigned k = 0; k < dma_unseen; ++k) dma_to[514 - dma_unseen + k] = dma_late[k];
    if (!dma_left) dma_unseen = 0;
    if (dma_rx >= 0) dma_regs[dma_rx].transfer_count = dma_left;
}
bool dma_channel_is_busy(uint ch)
{
    assert((int)ch == dma_rx);
    if (dma_hung) now_us += 100;
    if (dma_left) dma_run(below(8) ? below(4) : below(600));
    return dma_left != 0;
}
void dma_channel_abort(uint ch) { assert(dma_hung && ((int)ch == dma_rx || (int)ch == dma_tx)); if ((int)ch == dma_rx) { dma_left = dma_unseen = 0; dma_hung = false; } }
dma_channel_hw_t *dma_channel_hw_addr(uint ch) { assert((int)ch == dma_rx); return &dma_regs[ch]; }

int main(int argc, char **argv)
{
    const unsigned steps = argc > 1 ? strtoul(argv[1], NULL, 0) : 200000;
    static uint8_t buffer[64 * 512 + 8];
    unsigned long sectors = 0, reads = 0, written = 0;
    uint32_t at = 0;
    seed = argc > 2 ? strtoul(argv[2], NULL, 0) * 2654435761u | 1u : 1u;
    for (unsigned k = 0; k < sizeof(card); ++k) ((uint8_t *)card)[k] = (uint8_t)(rnd() >> 8);
    memcpy(shadow, card, sizeof(card));
    static const uint16_t sys[] = { 150, 252, 378, 504, 600, 640 };
    set_sys(504);
    has_crc = has_high = can_high = true;
    for (unsigned k = 0; k < 3 && disk_initialize(0); ++k) {}
    sdcard_measure();
    assert(bus_hz() == (PIO_BUS ? 50400000 : 24000000));
    if (PIO_BUS) {
        assert(sdcard_speed.mhz == 50);
        printf("sdcard: %u MHz, %u us a sector\n", sdcard_speed.mhz, sdcard_speed.us);
    }
    for (unsigned step = 0; step < steps; ++step) {
        const uint32_t mhz = bus_hz() / 1000000u;
        ++speeds[!high ? 0 : mhz < 33 ? 1 : mhz < 43 ? 2 : 3];
        unsigned n = below(3) ? 1 : 1 + below(below(8) ? 8 : 64);
        if (!below(5)) at = below(SECTORS);
        if (at + n > SECTORS) at = SECTORS - n;
        breaks = step / 5000 % 2 ? 40 : 0;
        if (!below(300)) {              /* the bus is not what it was */
            wire_mhz = !PIO_BUS || below(2) ? 100 : sys_clock / 16000000 + 1 + below(16);
            wire_noise = below(3) ? 3000 : 300;
        }
        switch (below(40)) {
            case 0: case 4: case 5: case 6: {
                if (n > 5 && below(2)) n = 2 + below(4);
                for (unsigned k = 0; k < n * 512u; k += 4) memcpy(buffer + k, &(uint32_t){ rnd() }, 4);
                const DRESULT r = disk_write(0, buffer, at, n);
                if (r != RES_OK && !breaks) { printf("step %u: write of sector %u, %u: result %d\n", step, at, n, r); return 1; }
                memcpy(shadow[at], r == RES_OK ? buffer : card[at], n * 512u);
                ++written;
                break;
            }
            case 1: {
                DWORD size = 0;
                assert(disk_ioctl(0, CTRL_SYNC, NULL) == RES_OK);
                if (!breaks) assert(disk_ioctl(0, GET_SECTOR_COUNT, &size) == RES_OK && size == SECTORS);
                if (!below(5) && wire_mhz == 100) set_sys(sys[below(8) ? below(5) : 5]);
                break;
            }
            case 7:
                sdcard_measure();
                assert(!PIO_BUS || breaks || noisy() || (sdcard_speed.us && sdcard_speed.mhz == (bus_hz() + 500000) / 1000000));
                break;
            case 2:
                if (!below(5) && wire_mhz == 100) set_sys(sys[below(8) ? below(5) : 5]);
                now_us += below(200000);
                sdcard_idle();
                break;
            case 3:                     /* the device starts again, the card does not */
                if (below(6)) break;
                ++resets;
                blocks = rnd() & 1;
                deaf = rnd() & 1;
                breaks = 0;
                has_crc = below(8); has_high = below(10); can_high = below(10); lies = !below(12); bad_high = !below(8); fragile = !below(8);
                if (below(2)) set_sys(sys[below(6)]);
                wire_mhz = !PIO_BUS || below(3) ? 100 : sys_clock / 16000000 + 1 + below(16);
                wire_noise = below(2) ? 300 : 30000;
                { unsigned tries = 0; while (disk_initialize(0)) assert(++tries < 4); }
                if (!has_crc || !has_high || !can_high || lies || bad_high || fragile || !PIO_BUS) assert(bus_hz() == plain_hz() && !high && (!lies || !crc_on));
                else if (wire_mhz == 100) assert(high && bus_hz() > 37000000);
                break;
            default: {
                memset(buffer, 0xA5, sizeof(buffer));
                sdcard_to_come = below(3) ? 0 : 1 + below(20);      /* (right or not) */
                const DRESULT r = disk_read(0, buffer, at, n);
                sdcard_to_come = 0;
                if (dma_left && below(2)) { now_us += below(100); dma_run(below(600)); }
                ++reads;
                sectors += n;
                if (r == RES_OK ? memcmp(buffer, shadow[at], n * 512u) : !breaks) { printf("step %u: sector %u, %u: result %d\n", step, at, n, r); return 1; }
                assert(buffer[n * 512u] == 0xA5);
                assert(high ? bus_hz() > 24000000 : bus_hz() == plain_hz());
                at += n;
            }
        }
    }
    printf("sdcard: %lu reads, %lu writes, %lu sectors read, %lu commands, %lu stopped, %lu errors of the card, %lu resets, %lu bits wrong on the bus; "
           "%lu steps at the plain speed, %lu in High Speed up to 33 MHz, %lu to 43, %lu to 51; %lu sectors by DMA, %lu of them hung: OK\n", reads, written, sectors,
           commands, stops, bad_tokens, resets, flips, speeds[0], speeds[1], speeds[2], speeds[3], dma_sectors, dma_hangs);
    return 0;
}
