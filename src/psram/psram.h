#pragma once

#include <inttypes.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

void psram_init(void);
void psram_read(uint32_t addr, void *buf, size_t sz);
void psram_write(uint32_t addr, void *buf, size_t sz);
void psram_read_dma(uint32_t addr, void *buf, size_t sz, void (*cb)(void));
void psram_write_dma(uint32_t addr, void *buf, size_t sz, void (*cb)(void));
uint32_t psram_write_dma_remaining();
uint32_t psram_read_dma_remaining();
void psram_wait_for_dma();
/* Waits for the DMA and its IRQ. Restarts the device if either is stuck. */
void psram_wait_for_dma_or_reboot(uint32_t timeout_us);
