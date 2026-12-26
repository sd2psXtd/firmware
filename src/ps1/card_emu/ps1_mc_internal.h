#pragma once

#include <stdint.h>
#include <stdbool.h>
#include <stdatomic.h>

typedef struct {
    /**
     * @brief Initialize the memory card backend and allocate resources
     */
    void (*init)(void);

    /**
     * @brief Deinitialize the memory card backend and free resources
     */
    void (*deinit)(void);

    /**
     * @brief End current transfer and reset the backend state
     */
    void (*reset)(void);

    void (*shutdown)(void);

    /* Core 0 card-switch maintenance. */
    bool (*idle)(void);
    void (*switch_delay)(uint32_t milliseconds);

    uint8_t (*recv_cntrl)(uint8_t *cmd);
    uint8_t (*recv_mc)(uint8_t *cmd);
    uint8_t (*receive_first)(uint8_t *cmd);
    void    (*respond)(uint8_t ch);
    void (*finish)(void);

    void (*startup)(void);

    /* MMCE FS fast ACK request (PS1_MMCE_FS_FAST_ACK_REQUEST): shorter ACK
     * delay for the rest of the current selection only; the next deselect
     * restores the stock delay. A backend without its own /ACK timing
     * ignores it. */
    void (*mmce_fast_ack)(void);

    /* Data without a per-byte /ACK. NULL if the backend cannot do it. Core 1
     * only, between two bytes: every received byte is consumed and no response
     * is queued.
     * arm: hand a word-aligned block to DMA, then /ACK the last received byte.
     *      The block must not change until wait returns. False if the selection
     *      ended; nothing is sent then.
     *      clock: 0, or how to follow an SCK with slow edges (PS1_BURST_*).
     * wait: true once the console has clocked every byte; the backend is back to
     *      normal responses. False if the selection ended first. */
    bool (*burst_arm)(const void *data, uint32_t length, uint8_t clock);
    bool (*burst_wait)(void);
} ps1_memory_card_backend_t;

/* Clock modes of a burst, from the client: 0, PS1_BURST_SLOW, or SLOW | FALLING | 0 to 3 bits EARLY. */
enum {
    PS1_BURST_EARLY = 3,   /* bits sent before the first clock, behind PS1_BURST_LEAD zero bytes */
    PS1_BURST_FALLING = 4, /* each bit follows the falling edge, not the rising one */
    PS1_BURST_SLOW = 8,    /* SCK input without hysteresis */
    PS1_BURST_LEAD = 4,
    PS1_BURST_REST_US = 2, /* SCK stays high this long: the console has clocked its last byte */
};

enum { PS1_RECEIVE_RESET, PS1_RECEIVE_EXIT, PS1_RECEIVE_OK };

extern volatile int ps1_mc_reset;
/* Backends poll for cancellation. The worker acquires the request before
   reading the mode and profile that Core 0 published before requesting exit. */
extern atomic_bool ps1_mc_exit_request;
extern volatile bool ps1_card_active;
