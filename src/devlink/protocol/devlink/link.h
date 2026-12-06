#ifndef DEVLINK_LINK_H
#define DEVLINK_LINK_H

#include "devlink/frame.h"

enum dl_role { DL_INITIATOR, DL_RESPONDER };

typedef struct {
    enum dl_role role;
    uint32_t session;
    uint16_t next_tx;
    uint16_t next_rx;
    bool active;
    bool hello_reply;
    bool peer_ready;
    bool tx_sent;
    bool has_ack;
    uint16_t tx_length;
    uint16_t rx_length;
    uint8_t tx[DL_PAYLOAD_SIZE];
    uint8_t rx[DL_PAYLOAD_SIZE];
} dl_link;

void dl_link_init(dl_link *link, enum dl_role role);
/* Start or replace the console session with a fresh nonzero identifier. */
bool dl_link_start(dl_link *link, uint32_t session);
bool dl_link_queue(dl_link *link, const uint8_t *payload, size_t length);
size_t dl_link_take(dl_link *link, uint8_t *out, size_t capacity);
/* Keep endpoint state fixed between prepare and complete. On abort, skip complete. */
bool dl_link_prepare(const dl_link *link, uint8_t out[DL_FRAME_SIZE]);
bool dl_link_complete(dl_link *link, const uint8_t out[DL_FRAME_SIZE],
                      const uint8_t in[DL_FRAME_SIZE]);

#endif
