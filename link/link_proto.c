/*
 * frank-386 — the link protocol helpers (frank-react drivers/link/link_proto.c)
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include "link_proto.h"

#include <string.h>

/* Bitwise CRC-32 (IEEE, reflected): only over control frames */
uint32_t link_crc32(const void *data, uint32_t len)
{
	const uint8_t *p = (const uint8_t *)data;
	uint32_t crc = 0xFFFFFFFFu;
	for (uint32_t i = 0; i < len; i++) {
		crc ^= p[i];
		for (int b = 0; b < 8; b++)
			crc = (crc >> 1) ^ (0xEDB88320u & -(crc & 1u));
	}
	return ~crc;
}

void link_frame_build(void *frame, uint16_t op, uint32_t seq, uint32_t arg0, uint32_t arg1,
		      const void *payload, uint32_t payload_len)
{
	uint8_t *f = (uint8_t *)frame;
	memset(f, 0, LINK_CTRL_BYTES);
	link_hdr_t *h = (link_hdr_t *)f;
	h->magic = LINK_MAGIC;
	h->op = op;
	h->proto_ver = LINK_PROTO_VER;
	h->seq = seq;
	h->arg0 = arg0;
	h->arg1 = arg1;
	if (payload && payload_len) {
		if (payload_len > LINK_PAYLOAD_BYTES)
			payload_len = LINK_PAYLOAD_BYTES;
		memcpy(f + sizeof(link_hdr_t), payload, payload_len);
	}
	h->crc = link_crc32(f, LINK_CTRL_BYTES);
}

int link_frame_check(const void *frame)
{
	const link_hdr_t *h = (const link_hdr_t *)frame;
	if (h->magic != LINK_MAGIC || h->proto_ver != LINK_PROTO_VER)
		return 0;
	uint8_t scratch[LINK_CTRL_BYTES];
	memcpy(scratch, frame, LINK_CTRL_BYTES);
	((link_hdr_t *)scratch)->crc = 0;
	return link_crc32(scratch, LINK_CTRL_BYTES) == h->crc;
}

uint32_t link_word_sum(const void *data, uint32_t bytes)
{
	const uint32_t *w = (const uint32_t *)data;
	uint32_t s = 0x9E3779B9u;
	for (uint32_t i = 0; i < bytes / 4; i++)
		s = ((s << 5) | (s >> 27)) + w[i];
	return s;
}
