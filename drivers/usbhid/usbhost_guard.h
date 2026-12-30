#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "tusb.h"
#include "host/hcd.h"

/* What TinyUSB's host driver cannot take: see usbhost_guard.c */
void usbhost_guard_init(uint8_t rhport);                    /* instead of tuh_init() */
void usbhost_guard_task(void);                              /* before tuh_task() */
bool usbhost_guard_event(hcd_event_t const *event);         /* interrupt; true: TinyUSB does not get it */
#if FAST16_STATS
/* Passes of usbhid_task() that found: a wake signal, a wrong toggle, a connect too many;
 * devices heard again on the other toggle */
extern uint32_t usbhost_guard_seen[4];
#endif
