#pragma once

#include "ps1/ps1_cardman.h"

int ps1_cardman_get_channel(void) { return 1; }
const char *ps1_cardman_get_folder_name(void) { return "Card1"; }
ps1_cardman_state_t ps1_cardman_get_state(void) { return PS1_CM_STATE_NORMAL; }
