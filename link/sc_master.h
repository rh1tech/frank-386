/*
 * frank-386 — the master's side of the slave's SD sector cache (FRANK Next).
 * See link_proto.h and sc_master.c.
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef SC_MASTER_H
#define SC_MASTER_H

#include <stdbool.h>
#include <stdint.h>

#include "link_proto.h"

/* Reset the slave and start asking for it. Called once clk_sys is final:
 * the link's timing is derived from it on both chips. */
void sc_start(void);
/* group (LBA / 8) into buf (LINK_GROUP_BYTES, 4-byte aligned SRAM); false: not held */
bool sc_get(uint32_t group, uint8_t *buf);
/* the group the master just read from the card */
void sc_put(uint32_t group, const uint8_t *buf);
/* groups a write has reached */
void sc_drop(uint32_t first_group, uint32_t count);
void sc_report(void);

#endif
