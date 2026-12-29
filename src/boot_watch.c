/*
 * A start that stops before core 1 shows a picture leaves nothing to look at.
 * So a step that takes more than STEP_MS, a fault and a panic restart the
 * board, and the next start does nothing but show where the last one was
 * (init_hardware()). If that does not work either, the LED blinks the number
 * of the step. It is on from main() to the end of the watch: one that stays
 * dark never came to main().
 *
 * After init_hardware() the watch goes on until DOS writes its first line
 * (boot_watch_go_on()): a start once stopped under the BIOS's table.
 *
 * What is known goes through the reset in the scratch registers of the
 * watchdog; the RESET button clears them, so the start after it is a usual one.
 */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include "pico/stdlib.h"
#include "hardware/irq.h"
#include "hardware/sync.h"
#include "hardware/structs/scb.h"
#include "hardware/structs/timer.h"
#include "hardware/structs/watchdog.h"
#include "hardware/watchdog.h"
#include "boot_watch.h"

#define STEP_MS     14000u
#define MAGIC       0xB7000000u     /* | step of the first stop << 16 | enum why << 8 | step */
#define ALARM_IRQ   TIMER1_IRQ_0
#define HARDFAULT   3u              /* its place in the vector table */
#define BOOT_CODE(name) __attribute__((noinline, used, section(".core0_stack_ext." #name))) name

enum why { SILENT = 0, SLOW, FAULT, PANIC };

/* watchdog_hw->scratch[]: 4 is the SDK's, and the ROM looks at 5 to 7 only with its number in 4 */
enum { STATE = 0, PC = 1, LR = 2, CFSR = 5, BFAR = 6, DETAIL = 7 };

static bool watching, hardware_up;
static uint32_t last_state, last_pc, last_lr, last_cfsr, last_bfar, last_detail;
static uint32_t old_hardfault;

static inline __attribute__((always_inline, noreturn)) void restart(uint32_t why, uint32_t pc, uint32_t lr)
{
    watchdog_hw->scratch[PC] = pc;
    watchdog_hw->scratch[LR] = lr;
    watchdog_hw->scratch[CFSR] = scb_hw->cfsr;
    watchdog_hw->scratch[BFAR] = scb_hw->bfar;
    watchdog_hw->scratch[STATE] |= why << 8;
    __dsb();
    watchdog_hw->ctrl |= WATCHDOG_CTRL_TRIGGER_BITS;
    for (;;) tight_loop_contents();
}

/* the frame: r0-r3, r12, lr, pc, xpsr */
void __attribute__((noreturn)) BOOT_CODE(boot_watch_frame)(const uint32_t *frame, uint32_t why)
{
    restart(why, frame[6], frame[5]);
}

/* The same in flash, once that is known to work */
void __attribute__((noreturn, noinline, used)) boot_watch_late_frame(const uint32_t *frame, uint32_t why)
{
    if (why == SLOW)
        watchdog_hw->scratch[DETAIL] = boot_watch_detail(watchdog_hw->scratch[STATE] & 0xFFu);
    restart(why, frame[6], frame[5]);
}

#define HANDLER(why, frame) \
    __asm volatile ("tst lr, #4\n ite eq\n mrseq r0, msp\n mrsne r0, psp\n movs r1, %0\n b.w " frame :: "i" (why))

static void __attribute__((naked)) BOOT_CODE(boot_watch_fault)(void) { HANDLER(FAULT, "boot_watch_frame"); }
static void __attribute__((naked)) BOOT_CODE(boot_watch_alarm)(void) { HANDLER(SLOW, "boot_watch_frame"); }
static void __attribute__((naked, noinline, used)) boot_watch_late_fault(void) { HANDLER(FAULT, "boot_watch_late_frame"); }
static void __attribute__((naked, noinline, used)) boot_watch_late_alarm(void) { HANDLER(SLOW, "boot_watch_late_frame"); }

/* The linker sends every call of panic() here (--wrap) */
void __real_panic(const char *format, ...) __attribute__((noreturn));
void __attribute__((noreturn)) __wrap_panic(const char *format, ...);
void __wrap_panic(const char *format, ...)
{
    if (watching)
        restart(PANIC, (uint32_t)format, (uint32_t)__builtin_return_address(0));
    __real_panic("%s", format ? format : "");
}

static void led(bool on)
{
#ifdef PICO_DEFAULT_LED_PIN
    gpio_put(PICO_DEFAULT_LED_PIN, on);
#else
    (void)on;
#endif
}

static uint32_t *vectors(void) { return (uint32_t *)scb_hw->vtor; }

void boot_watch_step(enum boot_step step)
{
    if (!watching) return;
    led(true);
    watchdog_hw->scratch[STATE] = (watchdog_hw->scratch[STATE] & 0xFFFF0000u) | step;
    timer1_hw->alarm[0] = timer1_hw->timerawl + STEP_MS * 1000u;
    watchdog_update();
}

void boot_watch_begin(void)
{
#ifdef PICO_DEFAULT_LED_PIN
    gpio_init(PICO_DEFAULT_LED_PIN);
    gpio_set_dir(PICO_DEFAULT_LED_PIN, GPIO_OUT);
#endif
    const uint32_t state = watchdog_hw->scratch[STATE];
    uint32_t first = 0;
    if ((state & 0xFF000000u) == MAGIC) {
        first = state >> 16 & 0xFFu;
        for (; first; busy_wait_ms(1500))       /* not even the report came */
            for (unsigned k = 0; k < first; ++k) {
                led(true);
                busy_wait_ms(250);
                led(false);
                busy_wait_ms(350);
            }
        first = state & 0xFFu;
        last_state = state;
        last_pc = watchdog_hw->scratch[PC];
        last_lr = watchdog_hw->scratch[LR];
        last_cfsr = watchdog_hw->scratch[CFSR];
        last_bfar = watchdog_hw->scratch[BFAR];
        last_detail = watchdog_hw->scratch[DETAIL];
    }
    watchdog_hw->scratch[DETAIL] = 0;
    watchdog_hw->scratch[STATE] = MAGIC | first << 16;
    old_hardfault = vectors()[HARDFAULT];
    vectors()[HARDFAULT] = (uint32_t)boot_watch_fault;
    irq_set_exclusive_handler(ALARM_IRQ, boot_watch_alarm);
    irq_set_priority(ALARM_IRQ, 0);
    hw_set_bits(&timer1_hw->inte, 1u);
    irq_set_enabled(ALARM_IRQ, true);
    watchdog_enable(STEP_MS + 2000u, true);
    watching = true;
    boot_watch_step(BOOT_MAIN);
}

/* From here on the code in CORE0_STACK_EXT may be overwritten */
void boot_watch_go_on(void)
{
    if (!watching) return;
    const uint32_t irq = save_and_disable_interrupts();
    hardware_up = true;
    irq_remove_handler(ALARM_IRQ, boot_watch_alarm);
    irq_set_exclusive_handler(ALARM_IRQ, boot_watch_late_alarm);
    vectors()[HARDFAULT] = (uint32_t)boot_watch_late_fault;
    __dsb();
    irq_set_enabled(ALARM_IRQ, true);       /* (without a handler it was switched off) */
    restore_interrupts(irq);
}

void boot_watch_end(void)
{
    if (!watching) return;
    watching = false;
    watchdog_disable();
    irq_set_enabled(ALARM_IRQ, false);
    timer1_hw->armed = 1u;
    hw_clear_bits(&timer1_hw->inte, 1u);
    timer1_hw->intr = 1u;
    irq_remove_handler(ALARM_IRQ, hardware_up ? boot_watch_late_alarm : boot_watch_alarm);
    vectors()[HARDFAULT] = old_hardfault;
    watchdog_hw->scratch[STATE] = 0;
    led(false);
}

/* A restart that was asked for (Ctrl+Alt+Del, the settings) is no start that
 * stopped. The linker sends every call here, as those of panic(). */
void __real_watchdog_reboot(uint32_t pc, uint32_t sp, uint32_t delay_ms);
void __wrap_watchdog_reboot(uint32_t pc, uint32_t sp, uint32_t delay_ms);
void __wrap_watchdog_reboot(uint32_t pc, uint32_t sp, uint32_t delay_ms)
{
    boot_watch_end();
    __real_watchdog_reboot(pc, sp, delay_ms);
}

bool boot_watch_failed(char what[56], char how[56])
{
    static const char *const step_text[BOOT_STEPS] = {
        "", "begin", "flash: quad enable", "clock of the CPU", "PSRAM", "PS/2", "USB host", "gamepad",
        "keys V, H, DEL", "SD card: mount", "SD card: files", "flash and PSRAM speed", "video (core 1)",
        "config.ini", "clocks of config.ini", "end", "report",
        "start of the PC", "BIOS", "BIOS: speed of the SD", "BIOS: memory test", "BIOS: vectors", "SD card: markers",
        "sound (core 1)", "beep", "INT 19h: ticks", "INT 19h: disk", "DOS"
    };
    if (!last_state) return false;
    const unsigned step = last_state & 0xFFu;
    snprintf(what, 56, "Last start stopped at step %u: %s", step, step < BOOT_STEPS ? step_text[step] : "?");
    switch (last_state >> 8 & 0xFFu) {
    case FAULT:
        snprintf(how, 56, "Fault PC %08lX LR %08lX CFSR %08lX %08lX", (unsigned long)last_pc,
                 (unsigned long)last_lr, (unsigned long)last_cfsr, (unsigned long)last_bfar);
        break;
    case PANIC:
        /* the text lies in flash, in this program as in the last */
        snprintf(how, 56, "Panic LR %08lX: %.30s", (unsigned long)last_lr,
                 last_pc >= XIP_BASE && last_pc < XIP_BASE + (4u << 20) ? (const char *)last_pc : "?");
        for (char *p = how; *p; ++p) if (*p == '\n') *p = ' ';
        break;
    case SLOW:
        snprintf(how, 56, "No end after %u s, PC %08lX LR %08lX %08lX", STEP_MS / 1000u, (unsigned long)last_pc,
                 (unsigned long)last_lr, (unsigned long)last_detail);
        break;
    default:
        snprintf(how, 56, "No end after %u s, interrupts off", (STEP_MS + 2000u) / 1000u);
    }
    return true;
}
