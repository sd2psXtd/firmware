#ifndef DEVLINK_LINK_H
#define DEVLINK_LINK_H

#include "devlink/frame.h"

/*
 * Sliding-window link (go-back-N) over console-initiated exchanges.
 *
 * Each side keeps up to DL_LINK_SLOTS unacknowledged frames and sends the
 * next one in every exchange while the peer's window allows. Receivers store
 * only the next expected sequence, acknowledge cumulatively, and advertise
 * how many more frames they can store. A frame still unacknowledged two
 * completed exchanges after it was sent is resent with everything after it.
 * Both sides prepare their frame before seeing the peer's, so an
 * acknowledgement arrives one exchange after the data.
 */
#ifndef DL_LINK_SLOTS
#define DL_LINK_SLOTS 8 /* power of two, 2..128 */
#endif

enum dl_role { DL_INITIATOR, DL_RESPONDER };

typedef struct {
    enum dl_role role;
    uint32_t session;
    bool active;
    bool hello_reply;
    bool has_ack;
    bool established;  /* data accepted or acknowledged in this session */
    uint32_t starts;   /* responder: sessions started, kept across resets */
    uint16_t rx_max;   /* own receive limit, advertised in HELLO */
    uint16_t peer_max; /* peer's receive limit */
    uint32_t exchanges;
    /* Transmit ring: tx_base is the oldest unacknowledged sequence. */
    uint16_t tx_base, tx_next, tx_high, tx_limit, tx_count;
    uint32_t tx_sent_at[DL_LINK_SLOTS];
    uint16_t tx_length[DL_LINK_SLOTS];
    uint8_t tx[DL_LINK_SLOTS][DL_PAYLOAD_MAX];
    /* Receive ring: next_rx is the next expected sequence. */
    uint16_t next_rx, rx_head, rx_count;
    uint16_t rx_length[DL_LINK_SLOTS];
    uint8_t rx[DL_LINK_SLOTS][DL_PAYLOAD_MAX];
} dl_link;

/* rx_max = DL_PAYLOAD_MAX; set link->rx_max before dl_link_start to lower it. */
void dl_link_init(dl_link *link, enum dl_role role);
/* Start or replace the console session with a fresh nonzero identifier. */
bool dl_link_start(dl_link *link, uint32_t session);
/* False while inactive, when the ring is full, or above the peer's limit. */
bool dl_link_queue(dl_link *link, const uint8_t *payload, size_t length);
unsigned dl_link_tx_free(const dl_link *link);
/* Oldest received payload, or 0 when none is waiting (or capacity is short). */
size_t dl_link_take(dl_link *link, uint8_t *out, size_t capacity);
/* Zero-copy variant: dl_link_peek returns the length and a pointer valid
 * until dl_link_drop. */
size_t dl_link_peek(const dl_link *link, const uint8_t **payload);
void dl_link_drop(dl_link *link);
/* Returns the frame length. Keep endpoint state fixed between prepare and
 * complete. On an aborted exchange, skip complete. */
size_t dl_link_prepare(const dl_link *link, uint8_t out[DL_FRAME_MAX]);
/* `in_length` is the number of bytes the exchange carried. */
bool dl_link_complete(dl_link *link, const uint8_t *out, const uint8_t *in, size_t in_length);

#endif
