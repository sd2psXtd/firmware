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
} ps1_memory_card_backend_t;

enum { PS1_RECEIVE_RESET, PS1_RECEIVE_EXIT, PS1_RECEIVE_OK };

extern volatile int ps1_mc_reset;
/* Backends poll for cancellation. The worker acquires the request before
   reading the mode and profile that Core 0 published before requesting exit. */
extern atomic_bool ps1_mc_exit_request;
extern volatile bool ps1_card_active;
