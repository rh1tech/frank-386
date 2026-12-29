/* Win+F9 in FAST16_STATS builds (not XLAT_LOG, whose Win+F9 is the log
 * window): where the guest is, appended to <SD_DATA_DIR>/hang.log. For a
 * program that hangs: what it executes, whether interrupts can reach it.
 * The request comes from the keyboard code; the samples and the file are
 * made by hang_dump_poll(), between CPU slices.
 * Ctrl+Alt+Del does the same and then restarts the board. */
#ifndef HANG_DUMP_H
#define HANG_DUMP_H
#include <stdbool.h>
#include <stdint.h>

void hang_dump_request(void);
bool hang_dump_and_restart(void);   /* false: the caller restarts it (asked twice) */
void hang_dump_poll(void);

/* The CPU's hidden state (xrip386/murm_adapter.inl) */
typedef struct {
    uint32_t gpr[8], eflags, ip;
    uint16_t seg[6];            /* ES CS SS DS FS GS */
    uint32_t base[6];
    bool pe, cs32, is_halted, in_shadow, irq, at_native_end, jit_busy, in_fault_scope;
} xrip_debug_t;
void xrip_debug_state(xrip_debug_t *d);
void i8259_debug_state(void *pic, uint8_t irr[2], uint8_t isr[2], uint8_t imr[2]);
#endif
