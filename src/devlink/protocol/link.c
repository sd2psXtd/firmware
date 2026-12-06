#include "devlink/link.h"

#include <string.h>

void dl_link_init(dl_link *link, enum dl_role role)
{
    *link = (dl_link){.role = role};
}

bool dl_link_start(dl_link *link, uint32_t session)
{
    if (link->role != DL_INITIATOR || !session || session == link->session) {
        return false;
    }
    dl_link_init(link, DL_INITIATOR);
    link->session = session;
    return true;
}

bool dl_link_queue(dl_link *link, const uint8_t *payload, size_t length)
{
    if (!link->active || link->tx_length || !length || length > DL_PAYLOAD_SIZE) {
        return false;
    }
    memcpy(link->tx, payload, length);
    link->tx_length = (uint16_t)length;
    return true;
}

size_t dl_link_take(dl_link *link, uint8_t *out, size_t capacity)
{
    size_t length = link->rx_length;
    if (!length || length > capacity) {
        return 0;
    }
    memcpy(out, link->rx, length);
    link->rx_length = 0;
    return length;
}

bool dl_link_prepare(const dl_link *link, uint8_t out[DL_FRAME_SIZE])
{
    dl_frame frame = {.type = DL_IDLE, .session = link->session};
    if (link->session && (!link->active || link->hello_reply)) {
        frame.type = DL_HELLO;
        frame.flags = link->rx_length ? 0 : DL_RX_READY;
    } else if (link->active) {
        if (!link->rx_length) {
            frame.flags |= DL_RX_READY;
        }
        if (link->has_ack) {
            frame.type = DL_ACK;
            frame.flags |= DL_ACK_VALID;
            frame.acknowledgement = (uint16_t)(link->next_rx - 1);
        }
        if (link->tx_length && link->peer_ready) {
            frame.type = DL_DATA;
            frame.sequence = link->next_tx;
            frame.length = link->tx_length;
            memcpy(frame.payload, link->tx, frame.length);
        }
    }
    return dl_frame_encode(&frame, link->role == DL_INITIATOR ? DL_SIO_ID : DL_TURNAROUND,
                           out);
}

bool dl_link_complete(dl_link *link, const uint8_t out[DL_FRAME_SIZE],
                      const uint8_t in[DL_FRAME_SIZE])
{
    const bool previously_sent = link->tx_sent;
    if (out[4] == DL_DATA) {
        link->tx_sent = true;
    }
    if (out[4] == DL_HELLO) {
        link->hello_reply = false;
    }
    if (link->role == DL_RESPONDER && in[0] != DL_SIO_ID) {
        return false;
    }
    dl_frame frame;
    if (!dl_frame_decode(&frame, in, DL_FRAME_SIZE)) {
        return false;
    }
    if (frame.type == DL_HELLO) {
        if (link->role == DL_RESPONDER) {
            if (frame.session != link->session) {
                dl_link_init(link, DL_RESPONDER);
                link->session = frame.session;
            }
            link->hello_reply = true;
        } else if (frame.session != link->session) {
            return false;
        }
        link->active = true;
        link->peer_ready = (frame.flags & DL_RX_READY) != 0;
        return true;
    }
    if (link->role == DL_INITIATOR && frame.type == DL_IDLE && !frame.session) {
        if (link->active) {
            dl_link_init(link, DL_INITIATOR);
        }
        return true;
    }
    if (!link->active || frame.session != link->session) {
        return false;
    }
    if (frame.type == DL_RESET) {
        dl_link_init(link, link->role);
        return true;
    }
    link->peer_ready = (frame.flags & DL_RX_READY) != 0;
    if ((frame.flags & DL_ACK_VALID) && link->tx_length && previously_sent &&
        frame.acknowledgement == link->next_tx) {
        link->tx_length = 0;
        link->tx_sent = false;
        ++link->next_tx;
    }
    if (frame.type == DL_DATA && !link->rx_length && frame.sequence == link->next_rx) {
        memcpy(link->rx, frame.payload, frame.length);
        link->rx_length = frame.length;
        link->has_ack = true;
        ++link->next_rx;
    }
    return true;
}
