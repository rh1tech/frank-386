/* What TinyUSB's driver and usbhost_guard.c need of the Pico SDK, on the host */
#pragma once
#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
typedef unsigned int uint;
typedef uint64_t absolute_time_t;
#define __not_in_flash_func(f) f
#define __no_inline_not_in_flash_func(f) f
#define __force_inline inline __attribute__((always_inline))
#define __unused __attribute__((unused))
#define __packed __attribute__((packed))
#define __packed_aligned __attribute__((packed, aligned(4)))
#define count_of(a) (sizeof(a) / sizeof((a)[0]))
#define panic(...) (printf("panic: " __VA_ARGS__), exit(3))
extern uint32_t test_us;
static inline absolute_time_t get_absolute_time(void) { return test_us; }
static inline uint32_t to_ms_since_boot(absolute_time_t t) { return (uint32_t)(t / 1000u); }
static inline void busy_wait_at_least_cycles(uint32_t n) { (void)n; }
static inline uint32_t save_and_disable_interrupts(void) { return 0; }
static inline void restore_interrupts(uint32_t s) { (void)s; }
/* hardware/irq.h, hardware/resets.h */
#define USBCTRL_IRQ 14
#define PICO_SHARED_IRQ_HANDLER_HIGHEST_ORDER_PRIORITY 0xff
typedef void (*irq_handler_t)(void);
static inline void irq_remove_handler(uint n, irq_handler_t h) { (void)n; (void)h; }
static inline void irq_add_shared_handler(uint n, irq_handler_t h, uint8_t p) { (void)n; (void)h; (void)p; }
static inline void irq_set_enabled(uint n, bool on) { (void)n; (void)on; }
static inline void reset_block(uint32_t b) { (void)b; }
static inline void unreset_block_wait(uint32_t b) { (void)b; }
