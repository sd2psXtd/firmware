#pragma once

/*
 * MX4SIO internals shared between Core 0 (physical SD, prefetch) and Core 1
 * (SIO2/SPI protocol). Same layout as FlipperMCE SDGecko Mode.
 *
 * Read prefetch is a single-producer/single-consumer ring:
 *  - Core 1 publishes a read request (lba, count) and bumps req_gen.
 *  - Core 0 fills slots[head % N] and then increments head.
 *  - Core 1 streams slots[tail % N] and increments tail once its DMA is done.
 * Slots tagged with an older generation are discarded by Core 1, so a
 * stop/seek never needs a lock and never touches a slot owned by Core 0.
 */

#include <stdbool.h>
#include <stdint.h>

#include "bigmem.h"

#define SDG_BLOCK_SIZE 512u
#define SDG_FRAME_SIZE (2u + SDG_BLOCK_SIZE + 2u) /* gap + token + data + CRC16 */
#define SDG_SLOT_COUNT 4u

#define SDG_TOKEN_START   0xFEu
#define SDG_TOKEN_ERROR   0x01u /* data error token: generic error */
#define SDG_TOKEN_MULTI   0xFCu /* CMD25 data block */
#define SDG_TOKEN_STOP    0xFDu /* CMD25 stop transmission */

typedef struct {
    uint8_t frame[SDG_FRAME_SIZE];
    uint32_t lba;
    uint32_t gen;
    uint16_t len; /* SDG_FRAME_SIZE, or 2 for a gap and an error token */
} sdg_slot_t;

typedef struct {
    sdg_slot_t slots[SDG_SLOT_COUNT];
    volatile uint32_t head; /* written by Core 0 only */
    volatile uint32_t tail; /* written by Core 1 only */

    /* Read request, written by Core 1 only (gen last). count 0 = stop. */
    volatile uint32_t req_lba;
    volatile uint32_t req_count;
    volatile uint32_t req_gen;
} sdg_ring_t;


/*
 * Write hand-off (Core 1 -> Core 0), one block at a time. Core 1 receives a
 * block into data[] (payload + CRC16), sets lba and then state = PENDING.
 * Core 0 writes it to the SD card and sets state = DONE_OK / DONE_ERROR.
 * Core 1 holds the bus busy meanwhile and sets state = FREE afterwards.
 */
enum {
    SDG_WBUF_FREE = 0,
    SDG_WBUF_PENDING,
    SDG_WBUF_DONE_OK,
    SDG_WBUF_DONE_ERROR,
};

typedef struct {
    uint8_t data[SDG_BLOCK_SIZE + 2u];
    volatile uint32_t lba;
    volatile uint32_t state;
} sdg_wbuf_t;


/* Card parameters, set by Core 0 before Core 1 is launched. */
typedef struct {
    uint32_t sectors; /* rounded down to a CSD v2 multiple (1024) */
    uint8_t cid[16];
    uint8_t csd[16];
} sdg_card_t;

extern sdg_card_t sdg_card;

/* Command trace (Core 1 -> Core 0) for UART debugging. Lossy when full. */
typedef struct {
    uint8_t cmd;  /* 0..63, | 0x80 for ACMD */
    uint8_t r1;
    uint32_t arg;
} sdg_trace_t;

#define SDG_TRACE_COUNT 32u

typedef struct {
    sdg_trace_t entries[SDG_TRACE_COUNT];
    volatile uint32_t head; /* Core 1 */
    volatile uint32_t tail; /* Core 0 */
    volatile uint32_t dropped;
} sdg_trace_ring_t;

/* The rings and the write buffer live in the memory the memory card leaves
 * unused in this mode (bigmem.h); mx4sio_start() clears them and
 * mx4sio_stop() clears them again for the card modes. may_alias: the
 * storage is declared with another type there. */
typedef struct __attribute__((may_alias)) {
    sdg_ring_t ring;
    sdg_wbuf_t wbuf;
    sdg_trace_ring_t trace;
} sdg_shared_t;

#define sdg_shared (*(sdg_shared_t *)(void *)bigmem.mx4sio)
#define sdg_ring   (sdg_shared.ring)
#define sdg_wbuf   (sdg_shared.wbuf)
#define sdg_trace  (sdg_shared.trace)

/* Statistics, written by Core 1, read by Core 0 */
typedef struct {
    volatile uint32_t blocks_sent;
    volatile uint32_t blocks_written;
    volatile uint32_t write_errors; /* CRC errors and failed SD writes */
    volatile uint32_t flushes;
} sdg_stats_t;

extern sdg_stats_t sdg_stats;

/* Set by Core 1 when the host sent the exit command (see mx4sio.h) */
extern volatile bool sdg_exit_request;

/* Stop handshake: Core 0 sets stop, Core 1 shuts its side down at a block
 * boundary, sets stopped and parks until Core 0 resets it. */
extern volatile bool sdg_core1_stop, sdg_core1_stopped;

/* CRC helpers (tables live in RAM, initialised by sdg_crc_init on Core 0) */
void sdg_crc_init(void);
uint8_t sdg_crc7(const uint8_t *data, uint32_t len);
uint16_t sdg_crc16(const uint8_t *data, uint32_t len);

/* Core 1 entry point */
void mx4sio_core1_main(void);

/* Core 0, with Core 1 reset: give PIO programs, state machines, DMA
 * channels and the SEL interrupt back */
void mx4sio_hw_release(void);
