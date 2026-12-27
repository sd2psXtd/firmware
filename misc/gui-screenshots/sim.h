#pragma once
/* Fake device state the stubs report to the GUI; scenarios set it before rendering. */
#include <stdbool.h>
#include <stdint.h>

typedef struct {
    int mode;              /* MODE_PS1 / MODE_PS2 */
    bool mca;              /* USB Mode = PS3 */
#if WITH_MX4SIO
    bool mx4sio;           /* Saved MX4SIO mode requested */
#endif
    int variant;           /* PS2_VARIANT_* */
    int magicgate;         /* 0 = no CIV deployed */
    uint32_t card_size;    /* PS2 card size in bytes */
    int card_idx, channel, card_state; /* *_CM_STATE_* */
    const char *folder;    /* card folder, e.g. "Card1" or a game ID */
    const char *title;     /* channel / game name shown on the main screen */
    uint8_t cardsize_mb, contrast, display_timeout, dim_timeout;
    bool tap_switches_card, flipped, ps1_autoboot, ps1_game_id, ps1_combos, ps2_autoboot, ps2_game_id;
    int civ_result;        /* keystore_deploy() return value */
} sim_state_t;

extern sim_state_t sim;
extern uint64_t sim_clock_us;
extern uint8_t sim_fb[64][128];

void sim_push_key(int key);
