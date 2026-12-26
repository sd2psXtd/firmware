#pragma once
#include "mock_pio.h"

typedef struct { uint size, dreq; bool read_increment; } dma_channel_config;
#define DMA_SIZE_8 0
#define DMA_SIZE_32 2
static uint32_t dma_claimed, dma_busy;
static uint32_t mock_dma_count[12];
static int dma_claim_unused_channel(bool required) {
    (void)required;
    for (int c = 0; c < 12; ++c)
        if (!(dma_claimed & (1u << c))) { dma_claimed |= 1u << c; return c; }
    assert(false);
    return -1;
}
static void dma_channel_unclaim(uint c) { assert(dma_claimed & (1u << c)); dma_claimed &= ~(1u << c); }
static void dma_channel_abort(uint c) { dma_busy &= ~(1u << c); }
static bool dma_channel_is_busy(uint c) { return dma_busy & (1u << c); }
static dma_channel_config dma_channel_get_default_config(uint c) { (void)c; return (dma_channel_config){DMA_SIZE_32, 0, true}; }
static void channel_config_set_transfer_data_size(dma_channel_config *c, uint size) { c->size = size; }
static void channel_config_set_read_increment(dma_channel_config *c, bool on) { c->read_increment = on; }
static void channel_config_set_dreq(dma_channel_config *c, uint dreq) { c->dreq = dreq; }
static void channel_config_set_high_priority(dma_channel_config *c, bool on) { (void)c; (void)on; }
static void dma_channel_configure(uint c, const dma_channel_config *config, volatile void *write, const volatile void *read,
                                  uint32_t count, bool start) {
    (void)config; (void)write; (void)read;
    assert(start && !dma_channel_is_busy(c));
    mock_dma_count[c] = count;
    dma_busy |= 1u << c;
}
