/*
 * frank-386 — the master's side of the slave's SD sector cache (FRANK Next).
 *
 * Groups of 8 sectors go to the slave (slave/sdcache) after the master has
 * read them from the card, and come back from it instead of the card when
 * it holds them. See link_proto.h. Modelled on frank-react's remote.c.
 *
 * Nothing here is required: a slave that is absent, not yet booted, at
 * another clock or answering wrongly just means every read goes to the card.
 * A failed exchange takes the link down; it is asked HELLO again a second
 * later, and a new epoch (the slave rebooted) means an empty cache anyway.
 *
 * SPDX-License-Identifier: MIT
 */
#include "sc_master.h"

#include <stdio.h>
#include <string.h>

#include "pico/stdlib.h"
#include "hardware/clocks.h"
#include "hardware/gpio.h"

#include "board_config.h"
#include "link_bus.h"
#include "link_pins.h"
#include "link_session.h"

static link_t link;
static uint8_t ctrl_tx[LINK_CTRL_BYTES] __attribute__((aligned(4)));
static uint8_t ctrl_rx[LINK_CTRL_BYTES] __attribute__((aligned(4)));
static link_session_t ses = { .link = &link, .ctrl_tx = ctrl_tx, .ctrl_rx = ctrl_rx };
static bool started, inited, up;
static uint32_t epoch, groups, errors;
static uint64_t next_probe_us;
static uint32_t probe_gap_us = 1000000;  /* doubles while nothing answers, to 64 s */
static uint32_t n_hits, n_misses, n_puts;

#define SC_TIMEOUT_US 20000u

static bool hello(void)
{
	ses.handshake_timeout_us = SC_TIMEOUT_US;
	if (!link_m_send_ctrl(&ses, LINK_OP_HELLO, 0, 0, NULL, 0) || !link_m_recv_ctrl(&ses) ||
	    link_rx_hdr(&ses)->op != LINK_OP_HELLO_ACK)
		return false;
	link_sc_info_t info;
	memcpy(&info, ctrl_rx + sizeof(link_hdr_t), sizeof info);
	if (info.sys_clk_hz != clock_get_hz(clk_sys)) {
		static bool told;
		if (!told) {
			told = true;
			printf("sdcache: the slave runs at %lu Hz, not %lu: not used\n",
			       (unsigned long)info.sys_clk_hz, (unsigned long)clock_get_hz(clk_sys));
		}
		return false;
	}
	if (info.epoch != epoch)
		printf("sdcache: the slave holds up to %lu groups (%lu MB), epoch %08lx\n", (unsigned long)info.groups,
		       (unsigned long)(info.groups * LINK_GROUP_BYTES >> 20), (unsigned long)info.epoch);
	epoch = info.epoch;
	groups = info.groups;
	return true;
}

static bool link_up(void)
{
	if (up)
		return true;
	if (!started)
		return false;
	uint64_t now = time_us_64();
	if (now < next_probe_us)
		return false;
	next_probe_us = now + probe_gap_us;
	if (!inited) {
		link_init(&link, LINK_PIO_MASTER, M_LINK_A_DATA_BASE, M_LINK_B_DATA_BASE, M_LINK_DB_OUT, M_LINK_DB_IN,
			  M_LINK_FS, true);
		/* (both chips at 504 MHz: 2.0, 50 MB/s; frank-react's) */
		link_set_bulk_clkdiv(&link, 2.0f);
		inited = true;
	}
	up = hello();
	/* (a HELLO nobody answers costs SC_TIMEOUT_US of a disk read) */
	if (up)
		probe_gap_us = 1000000;
	else if (probe_gap_us < 64000000)
		probe_gap_us *= 2;
	return up;
}

static void failed(const char *what, uint32_t group)
{
	errors++;
	if (errors < 8 || !(errors & (errors - 1)))
		printf("sdcache: %s of group %lu failed (%lu so far)\n", what, (unsigned long)group, (unsigned long)errors);
	up = false;
	next_probe_us = 0;
}

void sc_start(void)
{
	if (started)
		return;
	started = true;
#ifdef M_SLAVE_RUN_PIN
	/* A fresh slave: its cache must not outlive the card it was filled from
	 * (a card swapped while the master was off). RUN is wired on FRANK Next. */
	gpio_init(M_SLAVE_RUN_PIN);
	gpio_put(M_SLAVE_RUN_PIN, 0);
	gpio_set_dir(M_SLAVE_RUN_PIN, GPIO_OUT);
	busy_wait_us_32(1000);
	gpio_set_dir(M_SLAVE_RUN_PIN, GPIO_IN);  /* released: its 10K pull-up */
#endif
	/* the first HELLO after the slave has had time to boot (PSRAM, the link) */
	next_probe_us = time_us_64() + 300000;
}

bool sc_get(uint32_t group, uint8_t *buf)
{
	if (!link_up() || group >= 0x20000000u)
		return false;
	if (!link_m_send_ctrl(&ses, LINK_OP_GET, group, 0, NULL, 0) || !link_m_recv_ctrl(&ses) ||
	    link_rx_hdr(&ses)->op != LINK_OP_ACK) {
		failed("get", group);
		return false;
	}
	if (link_rx_hdr(&ses)->arg0) {
		n_misses++;
		return false;
	}
	if (link_m_bulk_recv(&ses, buf, LINK_GROUP_BYTES) && link_m_recv_ctrl(&ses) &&
	    link_rx_hdr(&ses)->op == LINK_OP_ACK && link_rx_hdr(&ses)->arg0 == link_word_sum(buf, LINK_GROUP_BYTES)) {
		n_hits++;
		return true;
	}
	failed("get", group);
	return false;
}

void sc_put(uint32_t group, const uint8_t *buf)
{
	if (!link_up())
		return;
	uint32_t sum = link_word_sum(buf, LINK_GROUP_BYTES);
	if (link_m_send_ctrl(&ses, LINK_OP_PUT, group, 0, NULL, 0) && link_m_bulk_send(&ses, buf, LINK_GROUP_BYTES) &&
	    link_m_recv_ctrl(&ses) && link_rx_hdr(&ses)->op == LINK_OP_ACK && link_rx_hdr(&ses)->arg0 == sum) {
		n_puts++;
		return;
	}
	failed("put", group);
}

void sc_drop(uint32_t first_group, uint32_t count)
{
	if (!link_up()) {
		/* Nothing it holds can be stale if it was never given anything;
		 * otherwise it may come back with the same epoch and old groups. */
		if (n_puts && started) {
			started = false;
			up = false;
			printf("sdcache: a write while the slave was unreachable: off until the next boot\n");
		}
		return;
	}
	if (link_m_send_ctrl(&ses, LINK_OP_DROP, first_group, count, NULL, 0) && link_m_recv_ctrl(&ses) &&
	    link_rx_hdr(&ses)->op == LINK_OP_ACK)
		return;
	/* A drop that may not have happened: the slave could still hold stale
	 * groups. Take the link down for good rather than risk serving them. */
	failed("drop", first_group);
	started = false;
	printf("sdcache: off until the next boot (a write's groups may be stale there)\n");
}

void sc_report(void)
{
	printf("sdcache: %s, %lu hits, %lu misses, %lu groups put, %lu errors\n",
	       up ? "up" : (started ? "down" : "off"), (unsigned long)n_hits, (unsigned long)n_misses,
	       (unsigned long)n_puts, (unsigned long)errors);
}
