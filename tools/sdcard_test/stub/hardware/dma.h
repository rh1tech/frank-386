/* Two channels of the DMA for drivers/sdcard: what they do is in sdcard_test.c */
#pragma once
#include "stub.h"
#define NUM_DMA_CHANNELS 16
enum { DMA_SIZE_8 };
typedef struct { bool read_up, write_up; uint dreq; } dma_channel_config;
typedef struct { volatile uint32_t transfer_count; } dma_channel_hw_t;
static inline void tight_loop_contents(void) {}
bool dma_channel_is_claimed(uint ch);
void dma_channel_claim(uint ch);
static inline dma_channel_config dma_channel_get_default_config(uint ch) { (void)ch; return (dma_channel_config){ true, false, 0 }; }
static inline void channel_config_set_transfer_data_size(dma_channel_config *c, int size) { (void)c; (void)size; }
static inline void channel_config_set_read_increment(dma_channel_config *c, bool up) { c->read_up = up; }
static inline void channel_config_set_write_increment(dma_channel_config *c, bool up) { c->write_up = up; }
static inline void channel_config_set_dreq(dma_channel_config *c, uint dreq) { c->dreq = dreq; }
void dma_channel_configure(uint ch, const dma_channel_config *c, volatile void *to, const volatile void *from, uint count, bool start);
bool dma_channel_is_busy(uint ch);
void dma_channel_abort(uint ch);
dma_channel_hw_t *dma_channel_hw_addr(uint ch);
