#include "bridge.h"
#include "devlink/link.h"
#include <stdatomic.h>
#include <string.h>

#include "shared.h"

/* Console -> host holds a 32-record burst (about 8 KB, more than a display
 * refresh pause of Core 0 at full link speed); host -> console 16. Both live
 * in the borrowed card buffer (shared.h). */
#define TO_USB_SIZE 32u
#define TO_SIO_SIZE 16u

typedef struct { dl_usb_record record; uint32_t usb_epoch, generation; } item;
typedef struct {
    _Atomic uint32_t head, tail;
    uint32_t size;
    item *slots;
} queue;

struct storage {
    item to_usb[TO_USB_SIZE], to_sio[TO_SIO_SIZE];
    uint32_t rx_epoch[DL_LINK_SLOTS]; /* owner at receipt, even while USB is full */
    dl_link link;                                   /* Core 1 */
    uint8_t reply[DL_FRAME_MAX], request[DL_FRAME_MAX]; /* Core 1 exchange buffers */
};
_Static_assert(sizeof(struct storage) <= DL_SHARED_BRIDGE_SIZE, "DevLink queues too large");
static queue to_usb = {.size = TO_USB_SIZE};
static queue to_sio = {.size = TO_SIO_SIZE};
static _Atomic uint32_t usb_epoch_shared;
static _Atomic uint32_t bytes_to_host, bytes_to_console;
static _Atomic bool linked, stalled;
static uint32_t observed_generation, observed_session; /* Core 0, last LINK taken */
static uint32_t generation, prepared_epoch, last_valid_us, now_us; /* Core 1 */
static bool expired; /* retain the negotiated link while polls are suspended */
static uint32_t usb_epoch;   /* Core 0: odd while the host holds the port */
static struct storage *storage;
static dl_link *link;           /* Core 1, &storage->link */
static struct { bool up; uint32_t session, generation; uint16_t rx_max; } published; /* Core 1 */
static bool publish_pending; /* Core 1 */

static item *slot_for_push(queue *q)
{
    uint32_t tail = atomic_load_explicit(&q->tail, memory_order_relaxed);
    uint32_t head = atomic_load_explicit(&q->head, memory_order_acquire);
    return tail - head == q->size ? NULL : &q->slots[tail % q->size];
}
static void commit_push(queue *q)
{
    atomic_store_explicit(&q->tail, atomic_load_explicit(&q->tail, memory_order_relaxed) + 1,
                          memory_order_release);
}
static item *peek(queue *q)
{
    uint32_t head = atomic_load_explicit(&q->head, memory_order_relaxed);
    if (head == atomic_load_explicit(&q->tail, memory_order_acquire)) return NULL;
    return &q->slots[head % q->size];
}
static void pop(queue *q)
{
    atomic_store_explicit(&q->head, atomic_load_explicit(&q->head, memory_order_relaxed) + 1,
                          memory_order_release);
}

void dl_bridge_link_record(dl_usb_record *record, bool up, uint32_t session, uint16_t rx_max)
{
    record->kind = DL_USB_LINK;
    record->length = DL_USB_LINK_SIZE;
    record->payload[0] = up;
    for (unsigned i = 0; i < 4; ++i)
        record->payload[1 + i] = (uint8_t)(session >> (8 * i));
    record->payload[5] = (uint8_t)rx_max;
    record->payload[6] = (uint8_t)(rx_max >> 8);
}

void dl_bridge_init(void)
{
    storage = (struct storage *)(void *)DL_SHARED;
    link = &storage->link;
    to_usb.slots = storage->to_usb;
    to_sio.slots = storage->to_sio;
    atomic_init(&to_usb.head, 0); atomic_init(&to_usb.tail, 0);
    atomic_init(&to_sio.head, 0); atomic_init(&to_sio.tail, 0);
    atomic_init(&usb_epoch_shared, 0);
    atomic_init(&bytes_to_host, 0); atomic_init(&bytes_to_console, 0);
    atomic_init(&linked, false);
    atomic_init(&stalled, false);
    observed_generation = observed_session = 0;
    generation = prepared_epoch = last_valid_us = now_us = 0;
    expired = false;
    usb_epoch = 0;
    memset(&published, 0, sizeof(published));
    publish_pending = false;
    dl_link_init(link, DL_RESPONDER);
}

/* ------------------------------------------------------------------ Core 0 */

void dl_bridge_usb_connected(bool connected)
{
    if (connected != (bool)(usb_epoch & 1u)) {
        ++usb_epoch;
        atomic_store_explicit(&usb_epoch_shared, usb_epoch, memory_order_release);
    }
}

bool dl_bridge_replayable(const dl_usb_record *record)
{
    /* Application header: little-endian TTY_OUT (0x0200), kind EVENT (2). */
    return record->kind == DL_USB_DATA && record->length >= 12 &&
           record->payload[0] == 0 && record->payload[1] == 2 && record->payload[2] == 2;
}

bool dl_bridge_usb_take(dl_usb_record *record)
{
    item *v;
    while ((v = peek(&to_usb)) != NULL && v->record.kind == DL_USB_DATA &&
           v->usb_epoch != usb_epoch && !dl_bridge_replayable(&v->record))
        pop(&to_usb); /* crossed DTR before Core 0 could collect it */
    if (!v) return false;
    *record = v->record;
    if (record->kind == DL_USB_LINK) {
        observed_generation = v->generation;
        observed_session = 0;
        for (unsigned i = 0; i < 4; ++i)
            observed_session |= (uint32_t)record->payload[1 + i] << (8 * i);
    }
    pop(&to_usb);
    return true;
}

bool dl_bridge_usb_submit(uint32_t session, const dl_usb_record *record)
{
    if (record->kind != DL_USB_DATA || !record->length || record->length > DL_PAYLOAD_SIZE ||
        !(usb_epoch & 1u) || !session || session != observed_session)
        return true; /* nothing a console could use: drop */
    item *v = slot_for_push(&to_sio);
    if (!v) return false;
    v->record = *record;
    v->usb_epoch = usb_epoch;
    v->generation = observed_generation;
    commit_push(&to_sio);
    return true;
}

/* ------------------------------------------------------------------ Core 1 */

/* Tell Core 0 about link changes, in order with the data around them. */
static void publish(void)
{
    bool up = link->active && !expired;
    atomic_store_explicit(&linked, up, memory_order_relaxed);
    atomic_store_explicit(&stalled, expired, memory_order_relaxed);
    uint32_t session = up ? link->session : 0;
    uint16_t rx_max = up ? link->peer_max : 0;
    if (generation != published.generation) {
        /* The console started a session, possibly a new one with the same
         * ID after a power cycle: host data for the old one is void, and
         * the host sees the old session end before the new one starts. */
        while (peek(&to_sio))
            pop(&to_sio);
        if (published.up) {
            item *down = slot_for_push(&to_usb);
            if (!down) {
                publish_pending = true;
                return;
            }
            dl_bridge_link_record(&down->record, false, 0, 0);
            down->generation = generation;
            commit_push(&to_usb);
            published.up = false;
            published.session = 0;
            published.rx_max = 0;
        }
        published.generation = generation;
        publish_pending = up;
    }
    if (!publish_pending &&
        up == published.up && session == published.session && rx_max == published.rx_max)
        return;
    item *v = slot_for_push(&to_usb);
    if (!v) {
        publish_pending = true; /* retried until there is room; latest state wins */
        return;
    }
    v->generation = generation;
    dl_bridge_link_record(&v->record, up, session, rx_max);
    commit_push(&to_usb);
    published.up = up;
    published.session = session;
    published.rx_max = rx_max;
    publish_pending = false;
}

static void drain_received(void)
{
    const uint8_t *payload;
    size_t length;
    while ((length = dl_link_peek(link, &payload)) != 0) {
        item *v = slot_for_push(&to_usb);
        if (!v) break; /* the link window closes until Core 0 catches up */
        v->usb_epoch = storage->rx_epoch[link->rx_head % DL_LINK_SLOTS];
        v->record.kind = DL_USB_DATA;
        v->record.length = length;
        memcpy(v->record.payload, payload, length);
        commit_push(&to_usb);
        dl_link_drop(link);
        atomic_fetch_add_explicit(&bytes_to_host, (uint32_t)length, memory_order_relaxed);
    }
}

/* The unsent suffix has no sequence numbers visible to the peer. If any
 * frame is in flight, its delivery is ambiguous. Send unbound IDLE until
 * the initiator handshakes again instead of retransmitting it or leaving a
 * hole in the sequence space. Already executed commands cannot be undone. */
static void cancel_transmit(void)
{
    if (link->tx_high != link->tx_base) {
        /* Preserve output from the last full-duplex exchange before the
         * forced handshake clears the receive ring. */
        drain_received();
        uint32_t starts = link->starts;
        dl_link_init(link, DL_RESPONDER);
        link->starts = starts;
    } else {
        link->tx_count = 0;
    }
}

void dl_bridge_sio_tick(uint32_t time_us)
{
    now_us = time_us;
    if (link->active && !expired && now_us - last_valid_us >= DL_STALL_US) {
        expired = true;
        ++generation;
        cancel_transmit();
    }
}

bool dl_bridge_reply_current(void)
{
    return prepared_epoch == atomic_load_explicit(&usb_epoch_shared, memory_order_acquire);
}

size_t dl_bridge_sio_prepare(uint8_t reply[DL_FRAME_MAX])
{
    uint32_t epoch = atomic_load_explicit(&usb_epoch_shared, memory_order_acquire);
    if (prepared_epoch != epoch) {
        cancel_transmit();
        prepared_epoch = epoch;
    }
    publish();
    drain_received();
    item *v;
    while ((v = peek(&to_sio)) != NULL) {
        if (v->usb_epoch != epoch || !link->active || expired || v->generation != generation ||
            v->record.length > link->peer_max) {
            pop(&to_sio); /* for a closed port or an earlier console session */
            continue;
        }
        if (!dl_link_queue(link, v->record.payload, v->record.length)) break;
        atomic_fetch_add_explicit(&bytes_to_console, (uint32_t)v->record.length, memory_order_relaxed);
        pop(&to_sio);
    }
    return dl_link_prepare(link, reply);
}

void dl_bridge_sio_complete(const uint8_t *reply, const uint8_t *request, size_t length)
{
    uint32_t starts = link->starts;
    uint16_t count = link->rx_count;
    if (dl_link_complete(link, reply, request, length)) {
        if (link->rx_count > count)
            storage->rx_epoch[(link->rx_head + count) % DL_LINK_SLOTS] = prepared_epoch;
        if (link->starts != starts)
            ++generation;
        last_valid_us = now_us;
        expired = false;
    }
}

void dl_bridge_stats(uint32_t *to_host, uint32_t *to_console)
{
    *to_host = atomic_load_explicit(&bytes_to_host, memory_order_relaxed);
    *to_console = atomic_load_explicit(&bytes_to_console, memory_order_relaxed);
}

uint8_t *dl_bridge_reply_buffer(void)
{
    return storage->reply;
}

uint8_t *dl_bridge_request_buffer(void)
{
    return storage->request;
}

void dl_bridge_release(void)
{
    memset(DL_SHARED, 0, DL_SHARED_USED);
}

bool dl_bridge_linked(void)
{
    return atomic_load_explicit(&linked, memory_order_relaxed);
}

bool dl_bridge_stalled(void)
{
    return atomic_load_explicit(&stalled, memory_order_relaxed);
}
