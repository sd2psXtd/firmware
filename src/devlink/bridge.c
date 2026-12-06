#include "bridge.h"
#include "devlink/link.h"
#include <stdatomic.h>
#include <string.h>

#define QUEUE_SIZE 4u

typedef struct { dl_usb_record record; uint32_t usb_epoch, link_epoch; } item;
typedef struct {
    _Atomic uint32_t head, tail;
    item slots[QUEUE_SIZE];
} queue;
static queue to_sio, to_usb;
static _Atomic uint32_t usb_epoch_shared, acknowledged_epoch, link_epoch_shared;
static _Atomic uint32_t bytes_to_host, bytes_to_console;
static uint32_t usb_epoch, observed_usb, link_epoch;
static uint32_t state_token, state_usb, state_link;
static bool usb_connected;
static dl_link link;

static bool push(queue *q, const item *v)
{
    uint32_t tail = atomic_load_explicit(&q->tail, memory_order_relaxed);
    uint32_t head = atomic_load_explicit(&q->head, memory_order_acquire);
    if (tail - head == QUEUE_SIZE) return false;
    q->slots[tail % QUEUE_SIZE] = *v;
    atomic_store_explicit(&q->tail, tail + 1, memory_order_release);
    return true;
}
static bool peek(queue *q, item *v)
{
    uint32_t head = atomic_load_explicit(&q->head, memory_order_relaxed);
    if (head == atomic_load_explicit(&q->tail, memory_order_acquire)) return false;
    *v = q->slots[head % QUEUE_SIZE];
    return true;
}
static void pop(queue *q)
{
    uint32_t head = atomic_load_explicit(&q->head, memory_order_relaxed);
    atomic_store_explicit(&q->head, head + 1, memory_order_release);
}
static void publish_link(bool active)
{
    /* Even is down; each publication gets a distinct generation. */
    link_epoch = (link_epoch + 2u) & ~1u;
    if (active) link_epoch |= 1u;
    atomic_store_explicit(&link_epoch_shared, link_epoch, memory_order_release);
}
void dl_bridge_init(void)
{
    atomic_init(&to_sio.head, 0); atomic_init(&to_sio.tail, 0);
    atomic_init(&to_usb.head, 0); atomic_init(&to_usb.tail, 0);
    atomic_init(&usb_epoch_shared, 0); atomic_init(&acknowledged_epoch, 0);
    atomic_init(&link_epoch_shared, 0);
    atomic_init(&bytes_to_host, 0); atomic_init(&bytes_to_console, 0);
    usb_epoch = observed_usb = link_epoch = state_token = state_usb = state_link = 0;
    usb_connected = false;
    dl_link_init(&link, DL_RESPONDER);
}
void dl_bridge_usb_connected(bool connected)
{
    if (connected != usb_connected) {
        usb_connected = connected;
        usb_epoch += 2u;
        atomic_store_explicit(&usb_epoch_shared, usb_epoch | (connected ? 1u : 0u), memory_order_release);
    }
}
uint32_t dl_bridge_usb_state(void)
{
    uint32_t ue = usb_epoch | (usb_connected ? 1u : 0u);
    uint32_t ack = atomic_load_explicit(&acknowledged_epoch, memory_order_acquire);
    uint32_t le = atomic_load_explicit(&link_epoch_shared, memory_order_acquire);
    bool active = usb_connected && ack == ue && (le & 1u);
    if (state_usb != ue || state_link != le || ((state_token & 1u) != (uint32_t)active)) {
        state_usb = ue; state_link = le;
        state_token = (state_token + 2u) & ~1u;
        if (active) state_token |= 1u;
    }
    return state_token;
}
bool dl_bridge_usb_submit(uint32_t state, const dl_usb_record *record)
{
    if (dl_bridge_usb_state() != state || !(state & 1u) || record->kind != DL_USB_DATA ||
        !record->length || record->length > DL_PAYLOAD_SIZE)
        return false;
    item v = {.record = *record, .usb_epoch = state_usb, .link_epoch = state_link};
    return push(&to_sio, &v);
}
bool dl_bridge_usb_take(uint32_t state, dl_usb_record *record)
{
    item v;
    if (dl_bridge_usb_state() != state)
        return false;
    while (peek(&to_usb, &v)) {
        pop(&to_usb);
        if ((state_token & 1u) && v.usb_epoch == state_usb && v.link_epoch == state_link) {
            *record = v.record; return true;
        }
    }
    return false;
}
static bool sync_usb(void)
{
    uint32_t ue = atomic_load_explicit(&usb_epoch_shared, memory_order_acquire);
    if (ue != observed_usb) {
        observed_usb = ue;
        dl_link_init(&link, DL_RESPONDER);
        publish_link(false);
        atomic_store_explicit(&acknowledged_epoch, ue, memory_order_release);
        return true;
    }
    return false;
}
void dl_bridge_sio_prepare(uint8_t reply[DL_FRAME_SIZE])
{
    item v = {0};
    sync_usb();
    if (link.active && (observed_usb & 1u)) {
        if (link.rx_length) {
            v.usb_epoch = observed_usb; v.link_epoch = link_epoch;
            v.record.kind = DL_USB_DATA; v.record.length = link.rx_length;
            memcpy(v.record.payload, link.rx, link.rx_length);
            if (push(&to_usb, &v)) {
                (void)dl_link_take(&link, v.record.payload, DL_PAYLOAD_SIZE);
                atomic_fetch_add_explicit(&bytes_to_host, v.record.length, memory_order_relaxed);
            }
        }
        while (peek(&to_sio, &v)) {
            if (v.usb_epoch != observed_usb || v.link_epoch != link_epoch) { pop(&to_sio); continue; }
            if (!dl_link_queue(&link, v.record.payload, v.record.length)) break;
            atomic_fetch_add_explicit(&bytes_to_console, v.record.length, memory_order_relaxed);
            pop(&to_sio);
        }
    } else {
        while (peek(&to_sio, &v)) pop(&to_sio);
    }
    (void)dl_link_prepare(&link, reply);
}
void dl_bridge_sio_complete(const uint8_t reply[DL_FRAME_SIZE], const uint8_t request[DL_FRAME_SIZE])
{
    uint32_t old_session = link.session;
    bool old_active = link.active;
    if (sync_usb() || !(observed_usb & 1u)) return;
    (void)dl_link_complete(&link, reply, request);
    if (old_active != link.active || old_session != link.session)
        publish_link(link.active);
}
void dl_bridge_stats(uint32_t *to_host, uint32_t *to_console)
{
    *to_host = atomic_load_explicit(&bytes_to_host, memory_order_relaxed);
    *to_console = atomic_load_explicit(&bytes_to_console, memory_order_relaxed);
}
