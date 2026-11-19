/*
 * frank-386 — FRANK Next slave (RP2350A, U6): an SD sector cache for the
 * master, in this chip's 8 MB PSRAM.
 *
 * The master reads the card in groups of 8 sectors (drivers/sdio/sd_sdio.c)
 * and puts each group here; a later read of it comes back over the link
 * instead of from the card. Protocol: link/link_proto.h; framing:
 * link/link_session.c (frank-react's, from murmgenesis). Shaped after
 * frank-react's slave page store (frank-react-mem).
 *
 * Direct mapped, 2048 groups of 4 KB: a group's slot is its number modulo
 * 2048, its tag in SRAM here, so the master spends no memory on it. Writes
 * reach the card first and DROP the groups they touch. The master resets
 * this chip (RUN) at its own boot, and a reset empties the cache.
 *
 * Console: UART1 on J4 (GPIO24 TX / GPIO25 RX), 115200.
 *
 * SPDX-License-Identifier: MIT
 */
#include <stdio.h>
#include <string.h>

#include "pico/stdlib.h"
#include "pico/rand.h"
#include "hardware/clocks.h"
#include "hardware/structs/qmi.h"
#include "hardware/vreg.h"

#include "link_bus.h"
#include "link_pins.h"
#include "link_session.h"
#include "psram_init.h"

#ifndef CPU_CLOCK_MHZ
#define CPU_CLOCK_MHZ 504
#endif
#ifndef CPU_VOLTAGE
#define CPU_VOLTAGE VREG_VOLTAGE_1_65
#endif

#define PSRAM_BASE  0x11000000u
#define PSRAM_BYTES (8u * 1024 * 1024)
#define GROUPS      (PSRAM_BYTES / LINK_GROUP_BYTES)
#define NO_TAG      0xFFFFFFFFu

static link_t link;
static uint8_t ctrl_tx[LINK_CTRL_BYTES] __attribute__((aligned(4)));
static uint8_t ctrl_rx[LINK_CTRL_BYTES] __attribute__((aligned(4)));
/* groups pass through SRAM: a DMA straight into PSRAM falls behind the wire */
static uint8_t bounce[LINK_GROUP_BYTES] __attribute__((aligned(4)));
static link_session_t ses = { .link = &link, .ctrl_tx = ctrl_tx, .ctrl_rx = ctrl_rx };
static uint32_t tag[GROUPS];
static uint32_t epoch;
static uint32_t n_get, n_hit, n_put, n_drop, n_bad;

/*
 * Flash QMI timing for overclocked operation (slave/src/main.c's). The XIP
 * flash divider is derived from the system clock: raising the core without
 * widening it runs the QSPI out of spec and the chip faults before main().
 */
#define FLASH_MAX_FREQ_MHZ 88

static void __no_inline_not_in_flash_func(set_flash_timings)(int cpu_mhz)
{
	const int clock_hz = cpu_mhz * 1000000;
	const int max_flash_freq = FLASH_MAX_FREQ_MHZ * 1000000;
	int divisor = (clock_hz + max_flash_freq - (max_flash_freq >> 4) - 1) / max_flash_freq;
	if (divisor == 1 && clock_hz >= 166000000)
		divisor = 2;
	int rxdelay = divisor;
	if (clock_hz / divisor > 100000000 && clock_hz >= 166000000)
		rxdelay += 1;
	qmi_hw->m[0].timing = 0x60007000 | rxdelay << QMI_M0_TIMING_RXDELAY_LSB | divisor << QMI_M0_TIMING_CLKDIV_LSB;
}

static uint8_t *slot_ptr(uint32_t group)
{
	return (uint8_t *)(PSRAM_BASE + (group % GROUPS) * LINK_GROUP_BYTES);
}

static void serve(uint16_t op)
{
	const link_hdr_t *h = link_rx_hdr(&ses);
	uint32_t a0 = h->arg0, a1 = h->arg1;
	switch (op) {
	case LINK_OP_HELLO: {
		link_sc_info_t info = { epoch, GROUPS, clock_get_hz(clk_sys), PSRAM_BYTES };
		link_s_send_ctrl(&ses, LINK_OP_HELLO_ACK, 0, 0, &info, sizeof info);
		break;
	}
	case LINK_OP_GET: {
		n_get++;
		bool held = tag[a0 % GROUPS] == a0;
		link_s_send_ctrl(&ses, LINK_OP_ACK, held ? 0 : 1, 0, NULL, 0);
		if (!held)
			break;
		memcpy(bounce, slot_ptr(a0), LINK_GROUP_BYTES);
		uint32_t sum = link_word_sum(bounce, LINK_GROUP_BYTES);
		if (link_s_bulk_send(&ses, bounce, LINK_GROUP_BYTES))
			link_s_send_ctrl(&ses, LINK_OP_ACK, sum, 0, NULL, 0);
		n_hit++;
		break;
	}
	case LINK_OP_PUT: {
		/* the slot is emptied first: a group half written is never held */
		tag[a0 % GROUPS] = NO_TAG;
		bool ok = link_s_bulk_recv(&ses, bounce, LINK_GROUP_BYTES);
		uint32_t sum = ok ? link_word_sum(bounce, LINK_GROUP_BYTES) : 0;
		if (ok) {
			memcpy(slot_ptr(a0), bounce, LINK_GROUP_BYTES);
			tag[a0 % GROUPS] = a0;
		} else
			n_bad++;
		link_s_send_ctrl(&ses, LINK_OP_ACK, sum, ok ? 0 : 1, NULL, 0);
		n_put++;
		break;
	}
	case LINK_OP_DROP:
		for (uint32_t g = a0; g - a0 < a1 && g - a0 < GROUPS; g++)
			if (tag[g % GROUPS] == g)
				tag[g % GROUPS] = NO_TAG;
		if (a1 > GROUPS)        /* (a write wider than the cache: all of it) */
			memset(tag, 0xFF, sizeof tag);
		link_s_send_ctrl(&ses, LINK_OP_ACK, 0, 0, NULL, 0);
		n_drop++;
		break;
	case LINK_OP_ECHO: {
		uint32_t n = a0 > sizeof bounce ? sizeof bounce : a0 & ~3u;
		if (link_s_bulk_recv(&ses, bounce, n))
			link_s_bulk_send(&ses, bounce, n);
		break;
	}
	default:
		n_bad++;
		break;
	}
}

int main(void)
{
	vreg_disable_voltage_limit();
	vreg_set_voltage(CPU_VOLTAGE);
	sleep_ms(10);
	set_flash_timings(CPU_CLOCK_MHZ);
	set_sys_clock_khz(CPU_CLOCK_MHZ * 1000, true);
	stdio_init_all();
	memset(tag, 0xFF, sizeof tag);
	psram_init(S_PSRAM_CS_PIN);
	bool psram_ok = psram_test();
	epoch = get_rand_32() | 1u;
	gpio_init(S_LED_PIN);
	gpio_set_dir(S_LED_PIN, GPIO_OUT);
	link_init(&link, LINK_PIO_SLAVE, S_LINK_B_DATA_BASE, S_LINK_A_DATA_BASE, S_LINK_DB_OUT, S_LINK_DB_IN, S_LINK_FS,
		  false);
	link_set_bulk_clkdiv(&link, 2.0f);
	printf("frank-386 sdcache: %lu MHz, %u groups (%u MB), PSRAM %s, epoch %08lx\n",
	       (unsigned long)(clock_get_hz(clk_sys) / 1000000), (unsigned)GROUPS,
	       (unsigned)(PSRAM_BYTES >> 20), psram_ok ? "ok" : "FAILED", (unsigned long)epoch);
	if (!psram_ok)
		for (;;)        /* (serving garbage is worse than not answering) */
			tight_loop_contents();
	uint32_t last = 0, idle = 0;
	for (;;) {
		uint16_t op = link_s_wait_ctrl(&ses, 1000000);
		if (op) {
			gpio_put(S_LED_PIN, 1);
			serve(op);
			gpio_put(S_LED_PIN, 0);
		} else if (++idle % 10 == 0 && n_get + n_put + n_drop != last) {
			last = n_get + n_put + n_drop;
			printf("sdcache: %lu gets, %lu hits, %lu puts, %lu drops, %lu refused\n", (unsigned long)n_get,
			       (unsigned long)n_hit, (unsigned long)n_put, (unsigned long)n_drop, (unsigned long)n_bad);
		}
	}
}
