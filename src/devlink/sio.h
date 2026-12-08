#pragma once

#include <stdatomic.h>

#include "devlink/frame.h"

bool devlink_sio_init(bool ps2);
void devlink_sio_deinit(void);
/* Call on Core 1 with the prepared reply frame. Returns the number of bytes
 * exchanged for a complete DevLink transaction, 0 otherwise. */
size_t devlink_sio_exchange(const uint8_t *reply, size_t reply_length,
                            uint8_t request[DL_FRAME_MAX], const atomic_bool *stop);
