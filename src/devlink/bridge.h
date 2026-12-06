#ifndef SD2PSX_DEVLINK_BRIDGE_H
#define SD2PSX_DEVLINK_BRIDGE_H

#include <stdbool.h>
#include <stdint.h>
#include "devlink/usb.h"

/* init occurs before core1 starts. The USB functions have exactly one core0
 * caller; the SIO functions have exactly one core1 caller. No reentrancy. */
void dl_bridge_init(void);
void dl_bridge_usb_connected(bool connected);
/* Odd: DTR and a console session are active; even: down. Each observed
 * replacement changes the token. Treat it as opaque, including on wrap. */
uint32_t dl_bridge_usb_state(void);
/* Pass the observed link state so that records arriving around a session
 * change cannot enter the replacement session. False on a full queue, a
 * stale state, or an invalid input. */
bool dl_bridge_usb_submit(uint32_t state, const dl_usb_record *record);
bool dl_bridge_usb_take(uint32_t state, dl_usb_record *record);
/* Exactly one prepare before a physically complete exchange; on abort skip
 * complete and prepare again. A disconnect cannot recall an in-flight reply. */
void dl_bridge_sio_prepare(uint8_t reply[DL_FRAME_SIZE]);
void dl_bridge_sio_complete(const uint8_t reply[DL_FRAME_SIZE],
                            const uint8_t request[DL_FRAME_SIZE]);
/* Display: payload bytes handed between the link and the USB queues since
 * init (console -> host, host -> console). Any core; wraps. */
void dl_bridge_stats(uint32_t *to_host, uint32_t *to_console);
#endif
