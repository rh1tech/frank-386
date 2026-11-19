/*
 * frank-386 — FRANK Next link protocol: the slave RP2350 as an SD sector
 * cache (slave/sdcache). The framing is frank-react's (link_proto.c,
 * link_session.c, from murmgenesis): control frames of LINK_CTRL_BYTES with
 * a CRC-32 over the whole frame, payloads as bulk transfers after them, a
 * word sum in an ACK after each payload.
 *
 * The unit is a group of 8 sectors (4 KB, LBA & ~7), which is what the
 * master reads from the card at once (sd_sdio.c). The slave keeps the tags
 * in its own SRAM and the groups in its 8 MB PSRAM; the master keeps
 * nothing, so this costs it no SRAM. The master resets the slave (its RUN)
 * at boot, so a cache never outlives the card it was filled from.
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef LINK_PROTO_H
#define LINK_PROTO_H

#include <stdint.h>

#define LINK_MAGIC        0x43535246u   /* "FRSC" — frank-386 sector cache */
#define LINK_PROTO_VER    1u
#define LINK_CTRL_BYTES   64u
#define LINK_GROUP_SECTORS 8u
#define LINK_GROUP_BYTES  (LINK_GROUP_SECTORS * 512u)

enum {
	LINK_OP_HELLO     = 0x0001,     /* M->S; S->M HELLO_ACK: link_sc_info_t */
	LINK_OP_HELLO_ACK = 0x0002,
	/* arg0 = group (LBA / 8). An ACK: arg0 0 = held, then the group (bulk)
	 * and an ACK with its word sum; arg0 1 = not held, nothing follows */
	LINK_OP_GET       = 0x0010,
	/* arg0 = group: the group follows (bulk), then an ACK, arg0 its word sum */
	LINK_OP_PUT       = 0x0011,
	/* arg0 = first group, arg1 = groups: dropped (a write reached the card); ACK */
	LINK_OP_DROP      = 0x0012,
	LINK_OP_ACK       = 0x0013,
	/* arg0 = bytes: a bulk test, echoed back */
	LINK_OP_ECHO      = 0x0020,
};

typedef struct __attribute__((packed)) {
	uint32_t magic;
	uint16_t op;
	uint16_t proto_ver;
	uint32_t seq;
	uint32_t arg0;
	uint32_t arg1;
	uint32_t crc;      /* CRC-32 of the whole frame with crc treated as 0 */
} link_hdr_t;

#define LINK_PAYLOAD_BYTES (LINK_CTRL_BYTES - sizeof(link_hdr_t))

typedef struct __attribute__((packed)) {
	uint32_t epoch;         /* random at the slave's boot: a reboot shows */
	uint32_t groups;        /* how many it holds at most */
	uint32_t sys_clk_hz;    /* the link's timing follows clk_sys: must be the master's */
	uint32_t psram_bytes;
} link_sc_info_t;

uint32_t link_crc32(const void *data, uint32_t len);
void link_frame_build(void *frame, uint16_t op, uint32_t seq, uint32_t arg0, uint32_t arg1,
		      const void *payload, uint32_t payload_len);
int link_frame_check(const void *frame);
/* a cheap check of a bulk payload: its 32-bit words summed (with a rotation) */
uint32_t link_word_sum(const void *data, uint32_t bytes);

#endif
