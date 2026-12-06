#pragma once

#include <stdatomic.h>

#include "devlink/frame.h"

bool devlink_sio_init(bool ps2);
void devlink_sio_deinit(void);
/* Call on Core 1. Return true for a complete DevLink frame. */
bool devlink_sio_exchange(const uint8_t reply[DL_FRAME_SIZE],
                          uint8_t request[DL_FRAME_SIZE], const atomic_bool *stop);
