/* The PIO's FIFOs for drivers/sdcard: what is behind them is in sdcard_test.c */
#pragma once
#include "stub.h"
typedef volatile uint8_t io_rw_8;
typedef struct { volatile uint32_t txf[4], rxf[4]; } pio_hw_t;
typedef pio_hw_t *PIO;
extern pio_hw_t pio_regs;
#define pio1 (&pio_regs)
#define NUM_PIO_STATE_MACHINES 4u
#define __time_critical_func(x) x
bool pio_sm_is_tx_fifo_full(PIO pio, uint sm);
bool pio_sm_is_rx_fifo_empty(PIO pio, uint sm);
void pio_sm_set_clkdiv(PIO pio, uint sm, float div);
#define pio_get_dreq(pio, sm, tx) ((tx) ? 1u : 2u)
static inline int pio_claim_unused_sm(PIO pio, bool must) { (void)pio; (void)must; return 2; }
