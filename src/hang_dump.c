/* See hang_dump.h. */
#include "hang_dump.h"
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <hardware/watchdog.h>
#include <pico/time.h>
#include "ff.h"
#include "board_config.h"
#include "mem.h"
#include "pc.h"
#include "i8254.h"
#include "fdos/xlat/xlat.h"
#include "boot_watch.h"

extern PC *pc;

#define SAMPLES 64u

typedef struct { uint16_t cs, ip; uint32_t linear, us; uint8_t flags; } sample_t;
static struct { FIL file; sample_t s[SAMPLES]; } *work;
static volatile bool requested, restarts;
static unsigned taken;

#define RESTART_MS 3000u            /* not longer, whatever the card does */

void hang_dump_request(void) { requested = true; }
bool hang_dump_and_restart(void)
{
    if (restarts) return false;
    watchdog_reboot(0, 0, RESTART_MS);
    return requested = restarts = true;
}

static void line(const char *format, ...)
{
    char text[128];
    va_list ap;
    va_start(ap, format);
    int n = vsnprintf(text, sizeof(text), format, ap);
    va_end(ap);
    UINT done;
    if (n > (int)sizeof(text) - 1) n = sizeof(text) - 1;
    if (n > 0) f_write(&work->file, text, (UINT)n, &done);
}

static void bytes(const char *name, uint32_t linear, unsigned count)
{
    line("%s %05lX:", name, (unsigned long)linear);
    for (unsigned k = 0; k < count; ++k)
        line(" %02X", linear + k < 0x110000u && !VGA_WINDOW(linear + k) ? pload8(linear + k) : 0xEEu);
    line("\r\n");
}

static void dump(void)
{
    static const char *const names[] = { "AX", "CX", "DX", "BX", "SP", "BP", "SI", "DI" };
    xrip_debug_t d;
    xrip_debug_state(&d);
    uint8_t irr[2], isr[2], imr[2];
    i8259_debug_state(pc->pic, irr, isr, imr);

    line("== hang.log, up %lu ms, " __DATE__ " " __TIME__ ", policy %u%s\r\n",
         (unsigned long)(time_us_64() / 1000u), xlat_policy, restarts ? ", Ctrl+Alt+Del" : "");
    for (unsigned k = 0; k < 8u; ++k) line("%s=%08lX ", names[k], (unsigned long)d.gpr[k]);
    line("\r\nCS:IP=%04X:%04lX SS=%04X DS=%04X ES=%04X FS=%04X GS=%04X EFLAGS=%05lX IF=%u DF=%u TF=%u\r\n",
         d.seg[1], (unsigned long)d.ip, d.seg[2], d.seg[3], d.seg[0], d.seg[4], d.seg[5],
         (unsigned long)d.eflags, (unsigned)(d.eflags >> 9 & 1u), (unsigned)(d.eflags >> 10 & 1u),
         (unsigned)(d.eflags >> 8 & 1u));
    line("pe=%u code32=%u halted=%u shadow=%u intr=%u native_done=%u jit_busy=%u\r\n", d.pe,
         d.cs32, d.is_halted, d.in_shadow, d.irq, d.at_native_end, d.jit_busy);
    line("PIC irr=%02X/%02X isr=%02X/%02X imr=%02X/%02X PIT0 mode=%d count=%d\r\n", irr[0], irr[1], isr[0],
         isr[1], imr[0], imr[1], pit_get_mode(pc->pit, 0), pit_get_initial_count(pc->pit, 0));
    line("BDA mode=%02X ticks=%08lX kbd=%04X/%04X\r\n", pload8(0x449), (unsigned long)pload32(0x46C),
         pload16(0x41A), pload16(0x41C));
#if BOOT_WATCH
    line("the mixer of core 1 is late by %ld us\r\n", (long)boot_watch_detail(BOOT_SOUND));
#endif
#if FAST16_STATS
    line("fast32 %lu ms %lu Kinsn\r\n", (unsigned long)(fast16_stats.fast32_us / 1000u),
         (unsigned long)(fast16_stats.fast32_insns / 1000u));
    line("fast16 %lu ms %lu Kinsn, xrip %lu ms %lu Kinsn, jit %lu ms %lu Kinsn, irqs %lu\r\n",
         (unsigned long)(fast16_stats.fast_us / 1000u), (unsigned long)(fast16_stats.fast_insns / 1000u),
         (unsigned long)(fast16_stats.xrip_us / 1000u), (unsigned long)(fast16_stats.xrip_insns / 1000u),
         (unsigned long)(fast16_stats.jit_us / 1000u), (unsigned long)(fast16_stats.jit_insns / 1000u),
         (unsigned long)fast16_stats.irqs);
#endif
    for (unsigned v = 0x08; v <= 0x10; ++v)
        line("INT%02X=%08lX%s", v, (unsigned long)pload32(v * 4u), v == 0x0Cu || v == 0x10u ? "\r\n" : " ");
    line("samples (CS:IP, i = IRQ waits, F = IF, us from the first):\r\n");
    for (unsigned k = 0; k < SAMPLES; ++k)
        line("%04X:%04X%s%s+%lu%s", work->s[k].cs, work->s[k].ip, work->s[k].flags & 1u ? "i" : "",
             work->s[k].flags & 2u ? "F" : "", (unsigned long)(work->s[k].us - work->s[0].us),
             k % 6u == 5u ? "\r\n" : "  ");
    line("\r\n");
    unsigned shown = 0;                 /* code at places far enough from each other */
    uint32_t places[8];
    for (unsigned k = 0; k < SAMPLES && shown < 8u; ++k) {
        bool near = false;
        for (unsigned j = 0; j < shown; ++j)
            near |= work->s[k].linear - (places[j] - 24u) < 48u;
        if (near) continue;
        places[shown++] = work->s[k].linear;
        bytes("code", work->s[k].linear - 24u, 48u);
    }
    for (unsigned k = 0; k < 4u; ++k)
        bytes("stack", d.base[2] + (uint16_t)(d.gpr[4] + 24u * k), 24u);
}

void hang_dump_poll(void)
{
    if (!requested)
        return;
    if (!work) {
        work = malloc(sizeof(*work));
        taken = 0;
        if (!work) {
            if (restarts) watchdog_reboot(0, 0, 0);
            requested = false;
            return;
        }
    }
    if (taken < SAMPLES) {
        xrip_debug_t d;
        xrip_debug_state(&d);
        work->s[taken++] = (sample_t){ d.seg[1], (uint16_t)d.ip, d.base[1] + d.ip, time_us_32(),
                                       (uint8_t)(d.irq | (d.eflags >> 9 & 1u) << 1) };
        return;
    }
    if (f_open(&work->file, SD_DATA_DIR_SLASH "hang.log", FA_WRITE | FA_OPEN_APPEND | FA_OPEN_ALWAYS) == FR_OK) {
        dump();
        f_close(&work->file);
    }
    if (restarts) watchdog_reboot(0, 0, 0);
    free(work);
    work = NULL;
    requested = false;
}
