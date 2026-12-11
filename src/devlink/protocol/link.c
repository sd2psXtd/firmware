#include "devlink/link.h"

#include <string.h>

#define SLOT(sequence) ((uint16_t)(sequence) & (DL_LINK_SLOTS - 1u))

typedef char dl_link_slots_power_of_two[(DL_LINK_SLOTS & (DL_LINK_SLOTS - 1)) == 0 &&
                                       DL_LINK_SLOTS >= 2 && DL_LINK_SLOTS <= 128 ? 1 : -1];

/* Signed distance a - b on the 16-bit sequence circle. */
static int distance(uint16_t a, uint16_t b)
{
    return (int16_t)(uint16_t)(a - b);
}

void dl_link_init(dl_link *link, enum dl_role role)
{
    memset(link, 0, sizeof(*link));
    link->role = role;
    link->rx_max = DL_PAYLOAD_MAX;
    link->peer_max = DL_PAYLOAD_MAX;
}

/* Clear the session state, keep role, receive limit and start count. */
static void reset(dl_link *link)
{
    uint16_t rx_max = link->rx_max;
    uint32_t starts = link->starts;
    dl_link_init(link, link->role);
    link->rx_max = rx_max;
    link->starts = starts;
}

bool dl_link_start(dl_link *link, uint32_t session)
{
    if (link->role != DL_INITIATOR || !session || session == link->session) {
        return false;
    }
    reset(link);
    link->session = session;
    return true;
}

unsigned dl_link_tx_free(const dl_link *link)
{
    return link->active ? DL_LINK_SLOTS - link->tx_count : 0;
}

bool dl_link_queue(dl_link *link, const uint8_t *payload, size_t length)
{
    if (!link->active || link->tx_count == DL_LINK_SLOTS || !length ||
        length > link->peer_max) {
        return false;
    }
    uint16_t sequence = (uint16_t)(link->tx_base + link->tx_count);
    memcpy(link->tx[SLOT(sequence)], payload, length);
    link->tx_length[SLOT(sequence)] = (uint16_t)length;
    ++link->tx_count;
    return true;
}

size_t dl_link_peek(const dl_link *link, const uint8_t **payload)
{
    if (!link->rx_count) {
        return 0;
    }
    *payload = link->rx[SLOT(link->rx_head)];
    return link->rx_length[SLOT(link->rx_head)];
}

void dl_link_drop(dl_link *link)
{
    if (link->rx_count) {
        ++link->rx_head;
        --link->rx_count;
    }
}

size_t dl_link_take(dl_link *link, uint8_t *out, size_t capacity)
{
    const uint8_t *payload;
    size_t length = dl_link_peek(link, &payload);
    if (!length || length > capacity) {
        return 0;
    }
    memcpy(out, payload, length);
    dl_link_drop(link);
    return length;
}

size_t dl_link_prepare(const dl_link *link, uint8_t out[DL_FRAME_MAX])
{
    dl_frame frame = {.type = DL_IDLE, .session = link->session};
    if (link->session) {
        frame.window = (uint8_t)(DL_LINK_SLOTS - link->rx_count);
    }
    if (link->session && (!link->active || link->hello_reply)) {
        frame.type = DL_HELLO;
        frame.length = DL_HELLO_PAYLOAD;
        frame.payload[0] = (uint8_t)link->rx_max;
        frame.payload[1] = (uint8_t)(link->rx_max >> 8);
    } else if (link->active) {
        if (link->has_ack) {
            frame.type = DL_ACK;
            frame.flags = DL_ACK_VALID;
            frame.acknowledgement = (uint16_t)(link->next_rx - 1u);
        }
        uint16_t next = link->tx_next;
        if (distance(next, link->tx_base) < link->tx_count &&
            distance(link->tx_limit, next) > 0) {
            frame.type = DL_DATA;
            frame.sequence = next;
            frame.length = link->tx_length[SLOT(next)];
            memcpy(frame.payload, link->tx[SLOT(next)], frame.length);
        }
    }
    return dl_frame_encode(&frame, link->role == DL_INITIATOR ? DL_SIO_ID : DL_TURNAROUND,
                           out);
}

/* Release frames up to and including `acknowledged`, if that is in flight. */
static void acknowledge(dl_link *link, uint16_t acknowledged)
{
    uint16_t next = (uint16_t)(acknowledged + 1u);
    int released = distance(next, link->tx_base);
    if (released <= 0 || released > distance(link->tx_high, link->tx_base)) {
        return;
    }
    link->tx_base = next;
    link->tx_count = (uint16_t)(link->tx_count - released);
    link->established = true;
    if (distance(link->tx_next, link->tx_base) < 0) {
        link->tx_next = link->tx_base;
    }
}

bool dl_link_complete(dl_link *link, const uint8_t *out, const uint8_t *in, size_t in_length)
{
    ++link->exchanges;
    if (out[4] == DL_DATA) {
        uint16_t sequence = (uint16_t)(out[9] | (out[10] << 8));
        int offset = distance(sequence, link->tx_base);
        if (offset >= 0 && offset < link->tx_count) {
            link->tx_sent_at[SLOT(sequence)] = link->exchanges;
            if (sequence == link->tx_next) {
                ++link->tx_next;
            }
            if (distance(link->tx_next, link->tx_high) > 0) {
                link->tx_high = link->tx_next;
            }
        }
    }
    if (out[4] == DL_HELLO) {
        link->hello_reply = false;
    }
    if (link->role == DL_RESPONDER && in[0] != DL_SIO_ID) {
        return false;
    }
    dl_frame frame;
    if (!dl_frame_decode(&frame, in, in_length)) {
        return false;
    }
    if (frame.type == DL_HELLO) {
        if (link->role == DL_RESPONDER) {
            /* An active initiator only sends HELLO as a calibration probe
             * (window 0). A full HELLO after data has flowed means the
             * console started over, possibly with the same session ID (a
             * fixed seed after a power cycle): start afresh either way. */
            bool restarted = frame.session == link->session && frame.window &&
                             link->established;
            if (frame.session != link->session || restarted) {
                reset(link);
                link->session = frame.session;
                ++link->starts;
            }
            link->hello_reply = true;
        } else if (frame.session != link->session) {
            return false;
        }
        if (!link->active) {
            link->tx_limit = (uint16_t)(link->tx_base + frame.window);
        }
        link->active = true;
        link->peer_max = DL_PAYLOAD_MAX;
        if (frame.length == DL_HELLO_PAYLOAD) {
            uint16_t max = (uint16_t)(frame.payload[0] | (frame.payload[1] << 8));
            link->peer_max = max && max < DL_PAYLOAD_MAX ? max : DL_PAYLOAD_MAX;
        }
        return true;
    }
    if (link->role == DL_INITIATOR && frame.type == DL_IDLE && !frame.session) {
        if (link->active) {
            reset(link);
        }
        return true;
    }
    if (!link->active || frame.session != link->session) {
        return false;
    }
    if (frame.type == DL_RESET) {
        uint32_t session = link->session;
        reset(link);
        if (link->role == DL_INITIATOR) {
            link->session = session; /* HELLO again in the same session */
        }
        return true;
    }
    if (frame.flags & DL_ACK_VALID) {
        acknowledge(link, frame.acknowledgement);
        link->tx_limit = (uint16_t)(frame.acknowledgement + 1u + frame.window);
    } else {
        link->tx_limit = (uint16_t)(link->tx_base + frame.window);
    }
    if (frame.type == DL_DATA && frame.sequence == link->next_rx &&
        link->rx_count < DL_LINK_SLOTS && frame.length <= link->rx_max) {
        uint16_t slot = SLOT(link->rx_head + link->rx_count);
        memcpy(link->rx[slot], frame.payload, frame.length);
        link->rx_length[slot] = frame.length;
        ++link->rx_count;
        ++link->next_rx;
        link->has_ack = true;
        link->established = true;
    }
    /* Go back: the oldest frame in flight should have been acknowledged by now. */
    if (distance(link->tx_high, link->tx_base) > 0 &&
        link->exchanges - link->tx_sent_at[SLOT(link->tx_base)] >= 2u) {
        link->tx_next = link->tx_base;
    }
    return true;
}
