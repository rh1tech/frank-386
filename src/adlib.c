/*
 * QEMU Proxy for OPL2/3 emulation by MAME team
 *
 * Copyright (c) 2004-2005 Vassili Karpov (malc)
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL
 * THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
 * THE SOFTWARE.
 */

#include <pico.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <stdlib.h>
#include "pico/time.h"
#include "adlib.h"
#if FAST16_STATS
#include "fdos/xlat/xlat.h"
#endif
#include "pc.h"
#include "emu8950/emu8950.h"
#include "audio_trace.h"
#include "audio_stats.h"

extern PC *pc;

/* __dmb() is a CMSIS intrinsic; pico.h should pull it in transitively,
 * but include cmsis_compiler.h explicitly as a fallback. */
#if defined(__has_include) && __has_include("cmsis_compiler.h")
#  include "cmsis_compiler.h"
#elif !defined(__dmb)
#  define __dmb()  __asm volatile ("dmb" ::: "memory")
#endif

#define ADLIB_DESC "Yamaha YM3812 (OPL2)"

/*
 * AdLib is asynchronous with respect to x86 execution.
 *
 * Guest OUT 388h only changes the address latch. OUT 389h publishes a compact
 * register/value command into an SPSC queue. A native timer on core0 (every
 * ADLIB_SERVICE_US) is the sole owner of the emu8950 state: it drains
 * commands, calls OPL_writeReg() and refills the PCM double-buffer, one
 * short tile per tick (see adlib_service()). Therefore FM generation no longer depends
 * on pc_step(), pc_service() or native-application yield frequency.
 *
 * PCM remains the existing core0->core1 double-buffer:
 *   ready[2]  — timer/core0 publishes a filled buffer;
 *               audio/core1 clears it after consumption.
 *   play_buf  — buffer currently consumed on core1.
 *   read_pos  — sample index within play_buf.
 */
#define ADLIB_CMD_COUNT 256u
#define ADLIB_CMD_MASK  (ADLIB_CMD_COUNT - 1u)

typedef struct {
    uint8_t reg;
    uint8_t value;
} AdlibCommand;

struct AdlibState {
    uint32_t freq;
    uint16_t adlibregmem[5], adlib_register;
    uint8_t  adlibstatus;
    OPL     *opl;

    /*
     * SPSC command queue. Producer is guest I/O on core0; consumer is the
     * native timer IRQ on the same core. Payload is written before cmd_head is
     * published, so an IRQ which arrives mid-enqueue simply sees the old head.
     */
    AdlibCommand cmd[ADLIB_CMD_COUNT];
    volatile uint16_t cmd_head;
    volatile uint16_t cmd_tail;
    uint32_t cmd_overflow_count;
    volatile uint8_t reset_requested;
    uint8_t  started;

    int16_t  buf[2][ADLIB_BATCH_SIZE];
    volatile uint8_t ready[2];  /* 1 = filled by Core 0, not yet consumed */
    uint8_t  play_buf;          /* Core 1: which buf is being played */
    uint8_t  fill_pos;          /* timer: samples rendered into the buffer
                                   being filled (in padding before read_pos) */
    uint32_t read_pos;          /* Core 1: next sample index in play_buf */

    repeating_timer_t timer;
    uint32_t underrun_count;
};

/*
 * OPL_calc_buffer_linear() produces 32-bit working samples.  Keep only a
 * small render tile here and convert into the long 16-bit playback queue.
 *
 * The tile is also the work done per timer tick. The timer IRQ and the
 * 44.1-kHz mixer IRQ (core0_periodic_isr) share core0 at the same priority,
 * so the mixer waits while a tile renders and then catches up, i.e. the
 * output holds one level and skips the missed samples. A whole 128-sample
 * batch took 200-290 us (AUDIO_TRACE "AU ev L", every 2.9 ms in UFO
 * GEOSCAPE): 9-13 samples held and skipped every batch, heard as crackle.
 * 16 samples keep the hold to about two samples.
 *
 * 16 int32 working samples. This scratch buffer is ordinary SRAM; it is not
 * in CORE0_STACK_EXT.
 */
#define ADLIB_RENDER_TILE 16u
/* Period, end to start. 16 samples per (200 us + render) is ~55k samples/s
 * even with a slow 90-us tile: enough margin over 44.1 kHz. */
#define ADLIB_SERVICE_US 200
_Static_assert(ADLIB_BATCH_SIZE <= 255, "fill_pos is uint8_t");
_Static_assert(ADLIB_BATCH_SIZE % ADLIB_RENDER_TILE == 0, "whole tiles");
_Static_assert(ADLIB_RENDER_TILE <= OPL_MAX_BATCH, "emu8950 work buffers");
#define ADLIB_QUEUE_SPIN_LIMIT 1000000u
static int32_t adlib_render_scratch[ADLIB_RENDER_TILE]
    __attribute__((aligned(4)));

static inline uint32_t adlib_canonical_port(uint32_t nport)
{
    switch (nport) {
    case 0x220: case 0x228: case 0x388: case 0x38a:
        return 0x388;
    case 0x221: case 0x229: case 0x389: case 0x38b:
        return 0x389;
    default:
        return nport;
    }
}

static inline void adlib_queue_command(AdlibState *s,
                                       uint8_t reg, uint8_t value)
{
    uint16_t head = s->cmd_head;
    uint16_t next = (uint16_t)((head + 1u) & ADLIB_CMD_MASK);

    uint32_t spins = 0;
    while (next == s->cmd_tail) {
        if (++spins >= ADLIB_QUEUE_SPIN_LIMIT) {
            /*
             * Do not leave guest OUT permanently blocked if the OPL consumer
             * stops making progress. The producer never touches emu8950:
             * recovery is requested and performed by adlib_service().
             */
            s->cmd_overflow_count++;
            __dmb();
            s->reset_requested = 1;
            return;
        }
    }
    __dmb();

    s->cmd[head].reg = reg;
    s->cmd[head].value = value;
    __dmb();
    s->cmd_head = next;
}

void adlib_write(void *opaque, uint32_t nport, uint32_t val)
{
    AdlibState *s = opaque;
    nport = adlib_canonical_port(nport);
    switch (nport) {
        case 0x388:
            s->adlib_register = val;
            break;
        case 0x389:
            if (s->adlib_register <= 4) {
                s->adlibregmem[s->adlib_register] = val;
                if (s->adlib_register == 4 && (val & 0x80)) {
                    s->adlibstatus = 0;
                    s->adlibregmem[4] = 0;
                }
            }
            adlib_queue_command(s, (uint8_t)s->adlib_register, (uint8_t)val);
            break;
    }
}

/* In SRAM: programs read the status 6 and 35 times after each write, to
 * wait (DMX: two million times in a demo of Doom). It has no timing here. */
uint32_t __not_in_flash_func(adlib_read)(void *opaque, uint32_t nport)
{
    AdlibState *s = opaque;
    /* Writes to a second chip reach the only one, but it has no status of its
     * own: Sierra's INSTALL.COM (The Incredible Machine) took it for a Pro
     * Audio Spectrum and did not look for the Sound Blaster any more. */
    if (nport == 0x38a || nport == 0x38b)
        return 0xFF;
    if (nport - 0x388u < 2u || nport - 0x220u < 2u || nport - 0x228u < 2u) {
        const uint8_t timers = s->adlibregmem[4];
        return s->adlibstatus = (timers ? 0x80 : 0) + (timers & 1) * 0x40 + (timers & 2) * 0x10;
    }
    return 0xFF;
}

static bool __not_in_flash_func(adlib_timer_callback)(repeating_timer_t *rt);

AdlibState *adlib_new()
{
    AdlibState *s = malloc(sizeof(AdlibState));
    if (!s)
        return NULL;

    memset(s, 0, sizeof(AdlibState));
    s->freq     = SOUND_FREQUENCY;
    s->play_buf = 0;
    s->read_pos = 0;
    s->opl = OPL_new(3579552, s->freq);
    if (!s->opl) {
        free(s);
        return NULL;
    }

#if ADLIB_CORE1
    /* Core 1's main loop renders (adlib_core1_poll), as in frank-dos on NX:
     * no timer IRQ on core 0. */
    (void)adlib_timer_callback;
    return s;
#endif
    /*
     * Run end-to-start, not start-to-start. OPL rendering happens inside this
     * IRQ and may exceed 1 ms; a negative period would then keep scheduling
     * already-overdue callbacks and can starve foreground guest execution.
     */
    if (!add_repeating_timer_us(ADLIB_SERVICE_US, adlib_timer_callback, s, &s->timer)) {
        /* No public OPL destructor exists in this backend. Keep old behaviour:
         * fail construction rather than run a polling-dependent half-device. */
        free(s);
        return NULL;
    }

    return s;
}

// call it 44100 times per sec from timer on core1 (ISR, so should be fast)
int16_t __not_in_flash_func(adlib_getsample)(AdlibState *s) {
    if (!s->opl) return 0;

    if (!s->ready[s->play_buf]) {
        s->underrun_count++;
#if AUDIO_STATS
        audio_stats_adlib_sample(s->started);
#endif
#if AUDIO_TRACE
        audio_trace.adlib_under_now = 1;
#endif
        return 0;
    }

    int16_t sample = s->buf[s->play_buf][s->read_pos++];
#if AUDIO_STATS
    audio_stats_adlib_sample(false);
#endif

    if (s->read_pos >= ADLIB_BATCH_SIZE) {
        /* Mark this buffer as consumed, switch to the other one. */
        s->ready[s->play_buf] = 0;
        s->play_buf ^= 1;
        s->read_pos = 0;
    }

    return sample;
}

/*
 * Core0 timer-owned service.
 *
 * Drain every register command first, then render at most one
 * ADLIB_RENDER_TILE into the first buffer (from play_buf) that is not ready.
 * A partly rendered buffer is never ready, so it stays that buffer across
 * ticks, also after the consumer switches play_buf to it. The buffer is
 * published when its last tile is rendered.
 */
static void __not_in_flash_func(adlib_service)(AdlibState *s)
{
    if (!s->opl)
        return;

    if (s->reset_requested) {
        /*
         * Recovery is intentionally core1-only. Publish all currently queued
         * slots as free first, then reset the OPL and discard already-rendered
         * PCM. Commands published by core0 after this head snapshot remain in
         * the queue and are consumed below, rebuilding the music state.
         */
        __dmb();
        uint16_t reset_head = s->cmd_head;
        s->cmd_tail = reset_head;

        OPL_reset(s->opl);
        s->started = 0;

        /* Drop PCM generated from the pre-reset OPL state. */
        s->ready[0] = 0;
        s->ready[1] = 0;
        s->play_buf = 0;
        s->read_pos = 0;
        s->fill_pos = 0;

        __dmb();
        s->reset_requested = 0;
    }

#if AUDIO_TRACE || AUDIO_STATS
    const uint32_t at_start = time_us_32();
    uint32_t at_cmds = 0;
#endif
    uint16_t tail = s->cmd_tail;
    uint16_t head = s->cmd_head;
    __dmb();    /* the payloads published before head (core 0, ADLIB_CORE1) */

    while (tail != head) {
        AdlibCommand command = s->cmd[tail];
        tail = (uint16_t)((tail + 1u) & ADLIB_CMD_MASK);
        OPL_writeReg(s->opl, command.reg, command.value);
        s->started = 1;
#if AUDIO_TRACE || AUDIO_STATS
        at_cmds++;
#endif
    }
    __dmb();    /* the payloads read before the slots are given back */
    s->cmd_tail = tail;

    /*
     * Before the first guest command there is no FM state worth advancing.
     * This avoids spending timer time on an enabled-but-unused AdLib device.
     */
    if (!s->started)
        return;

#if AUDIO_TRACE || AUDIO_STATS
    uint32_t at_render = 0;
    bool at_rendered = false;
#endif
    for (int i = 0; i < 2; ++i) {
        uint8_t fill_buf = (uint8_t)((s->play_buf + i) & 1u);
        if (s->ready[fill_buf])
            continue;

        const uint32_t pos = s->fill_pos;
        uint32_t count = ADLIB_BATCH_SIZE - pos;
        if (count > ADLIB_RENDER_TILE)
            count = ADLIB_RENDER_TILE;

#if AUDIO_TRACE || AUDIO_STATS
        at_render = time_us_32();
        at_rendered = true;
#endif
        OPL_calc_buffer_linear(s->opl, adlib_render_scratch, count);
#if AUDIO_TRACE || AUDIO_STATS
        at_render = time_us_32() - at_render;
#endif

        /* -O3 would unroll this for the constant tile bound: +380 bytes
         * of main-SRAM code (.time_critical). Keep it a loop. */
#pragma GCC unroll 1
        for (uint32_t j = 0; j < count; ++j) {
            int32_t sample = adlib_render_scratch[j] * 4; /// TODO: ensure x4
            if (sample > 32767)
                sample = 32767;
            else if (sample < -32768)
                sample = -32768;
            s->buf[fill_buf][pos + j] = (int16_t)sample;
        }

        if (pos + count < ADLIB_BATCH_SIZE) {
            s->fill_pos = (uint8_t)(pos + count);
        } else {
            s->fill_pos = 0;
            __dmb();
            s->ready[fill_buf] = 1;
        }
        break;  /* At most one tile per timer tick. */
    }
#if AUDIO_TRACE
    audio_trace_adlib_svc(at_start, at_cmds, at_render, at_rendered);
#endif
#if AUDIO_STATS
    audio_stats_adlib_svc(at_start, at_cmds, at_render, at_rendered);
#endif
}

static bool __not_in_flash_func(adlib_timer_callback)(repeating_timer_t *rt)
{
    AdlibState *s = (AdlibState *)rt->user_data;

    if (!pc || !pc->adlib_enabled)
        return true;

#if FAST16_STATS
    const uint32_t t0 = time_us_32();
#endif
    adlib_service(s);
#if FAST16_STATS
    fast16_stats.synth_us += time_us_32() - t0;
#endif
    return true;
}

#if ADLIB_CORE1
/* Core 1's main loop, between its other work: one tile a call at most. The
 * mixer (adlib_getsample) runs on core 1 too (AUDIO_MIXER_CORE1), so the
 * PCM buffers have one owner; only the command queue crosses cores. Video
 * line IRQs on core 1 preempt this loop. */
void __not_in_flash_func(adlib_core1_poll)(AdlibState *s)
{
    if (!s || !pc || !pc->adlib_enabled)
        return;
    adlib_service(s);
}
#endif

uint32_t adlib_underruns(AdlibState *s) {
    uint32_t u = s->underrun_count;
    s->underrun_count = 0;
    return u;
}
