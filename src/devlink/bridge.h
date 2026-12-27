#ifndef SD2PSX_DEVLINK_BRIDGE_H
#define SD2PSX_DEVLINK_BRIDGE_H

#include <stdbool.h>
#include <stdint.h>
#include "devlink/usb.h"

/*
 * Between the console link (Core 1) and the USB data port (Core 0).
 *
 * The link runs whether or not a host has the port open. Console packets and
 * link changes reach Core 0 in order through one queue (DATA and LINK
 * records). Host packets are tagged with the USB connection and the console
 * session the host was told about; Core 1 drops them if either changed.
 *
 * init occurs before core1 starts. The USB functions have exactly one core0
 * caller; the SIO functions have exactly one core1 caller. No reentrancy.
 */
void dl_bridge_init(void);
/* Core 1 exchange buffers (DL_FRAME_MAX bytes each), valid after dl_bridge_init. */
uint8_t *dl_bridge_reply_buffer(void);
uint8_t *dl_bridge_request_buffer(void);
/* After DevLink Mode (both cores stopped): give the borrowed card buffer back. */
void dl_bridge_release(void);

/* Core 0 */
void dl_bridge_usb_connected(bool connected);
/* Only TTY output may outlive the host that owned the port at receipt. */
bool dl_bridge_replayable(const dl_usb_record *record);
/* Next console record (DATA or LINK), oldest first. */
bool dl_bridge_usb_take(dl_usb_record *record);
/* Queue a host DATA record for console `session` (from the last LINK record
 * passed on). False only when the queue is full: retry later. Records for a
 * stale session are accepted and dropped. */
bool dl_bridge_usb_submit(uint32_t session, const dl_usb_record *record);

/* Core 1: sample the wraparound clock before preparing each exchange. */
#define DL_STALL_US 2000000u
void dl_bridge_sio_tick(uint32_t time_us);
/* Recheck at selection, before transmitting a prepared DATA frame. */
bool dl_bridge_reply_current(void);

/* Core 1: exactly one prepare before a physically complete exchange; on
 * abort skip complete and prepare again. Returns the reply frame length. */
size_t dl_bridge_sio_prepare(uint8_t reply[DL_FRAME_MAX]);
void dl_bridge_sio_complete(const uint8_t *reply, const uint8_t *request, size_t length);

/* Display: payload bytes handed between the link and the USB queues since
 * init (console -> host, host -> console), and whether a console is linked.
 * Any core; counters wrap. */
void dl_bridge_stats(uint32_t *to_host, uint32_t *to_console);
bool dl_bridge_linked(void);
bool dl_bridge_stalled(void);

/* Encode a LINK record body. */
void dl_bridge_link_record(dl_usb_record *record, bool up, uint32_t session, uint16_t rx_max);
#endif
