/* What drivers/sdcard/sdcard.c needs of the SDK: the bus is in sdcard_test.c */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
typedef unsigned uint;
typedef uint64_t absolute_time_t;
extern uint64_t now_us;
#define KHZ 1000
#define MHZ 1000000
#define __not_in_flash_func(x) x
#define unlikely(x) (x)
#define spi0 ((void *)0)
enum { GPIO_OUT = 1, GPIO_FUNC_SPI = 1, SPI_CPOL_0 = 0, SPI_CPHA_0 = 0, SPI_MSB_FIRST = 1 };
static inline absolute_time_t get_absolute_time(void) { return now_us; }
static inline uint32_t to_ms_since_boot(absolute_time_t t) { return (uint32_t)(t / 1000u); }
static inline uint32_t time_us_32(void) { return (uint32_t)now_us; }
static inline void sleep_ms(uint32_t ms) { now_us += ms * 1000u; }
static inline void gpio_init(uint p) { (void)p; }
static inline void gpio_pull_up(uint p) { (void)p; }
static inline void gpio_set_dir(uint p, int d) { (void)p; (void)d; }
static inline void gpio_set_function(uint p, int f) { (void)p; (void)f; }
static inline uint spi_init(void *b, uint hz) { (void)b; return hz; }
static inline uint spi_set_baudrate(void *b, uint hz) { (void)b; return hz; }
static inline void spi_set_format(void *b, uint n, int o, int a, int m) { (void)b; (void)n; (void)o; (void)a; (void)m; }
enum { clk_sys };
extern uint32_t sys_clock;
static inline uint32_t clock_get_hz(int c) { (void)c; return sys_clock; }
void gpio_put(uint pin, int v);
int spi_write_read_blocking(void *bus, const uint8_t *out, uint8_t *in, size_t n);
int spi_read_blocking(void *bus, uint8_t with, uint8_t *in, size_t n);
int spi_write_blocking(void *bus, const uint8_t *out, size_t n);
void *dos_api_memcpy(void *d, const void *s, size_t n);
void *dos_api_memcpy_block(void *d, const void *s, size_t n);
#define PSRAM_BASE_ADDR 0x11000000u
typedef struct { volatile uint32_t dr; } spi_hw_t;
extern spi_hw_t spi_regs;
#define spi_get_hw(bus) (&spi_regs)
#define spi_get_dreq(bus, tx) ((tx) ? 1u : 2u)
