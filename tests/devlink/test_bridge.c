#undef NDEBUG
#include "bridge.h"
#include "devlink/link.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

static dl_link console;

/* One PS1 exchange between the console link and the bridge. */
static void exchange(void)
{
    uint8_t reply[DL_FRAME_MAX] = {0}, request[DL_FRAME_MAX] = {0};
    size_t reply_length = dl_bridge_sio_prepare(reply);
    size_t request_length = dl_link_prepare(&console, request);
    assert(reply_length && request_length);
    size_t length = reply_length > request_length ? reply_length : request_length;
    dl_bridge_sio_complete(reply, request, length);
    (void)dl_link_complete(&console, request, reply, length);
}

static bool take(dl_usb_record *record, uint8_t kind)
{
    if (!dl_bridge_usb_take(record))
        return false;
    assert(record->kind == kind);
    return true;
}

static uint32_t link_session(const dl_usb_record *record)
{
    uint32_t session = 0;
    for (unsigned i = 0; i < 4; ++i)
        session |= (uint32_t)record->payload[1 + i] << (8 * i);
    return session;
}

int main(void)
{
    dl_usb_record record;
    dl_bridge_init();
    dl_link_init(&console, DL_INITIATOR);
    assert(dl_link_start(&console, 1));

    /* The console links without a host. */
    for (unsigned i = 0; i < 3; ++i)
        exchange();
    assert(console.active && dl_bridge_linked());
    assert(take(&record, DL_USB_LINK) && record.payload[0] == 1 && link_session(&record) == 1);
    assert(record.payload[5] == (uint8_t)DL_PAYLOAD_MAX);

    /* Console output streams into the queue, one frame per exchange. */
    uint8_t payload[DL_PAYLOAD_MAX];
    unsigned sent = 0, exchanges = 0;
    while (sent < 32 || console.tx_count) {
        memset(payload, (int)sent, sizeof(payload));
        if (sent < 32 && dl_link_queue(&console, payload, sizeof(payload)))
            ++sent;
        exchange();
        ++exchanges;
        assert(exchanges < 100);
    }
    for (unsigned i = 0; i < 32; ++i) {
        assert(take(&record, DL_USB_DATA) && record.length == DL_PAYLOAD_MAX);
        assert(record.payload[0] == (uint8_t)i);
    }
    assert(!dl_bridge_usb_take(&record));

    /* A full queue closes the console's window instead of losing data:
       32 queued + 4 in the adapter link + 4 waiting in the console. */
    for (sent = 0; sent < 40; ) {
        if (dl_link_queue(&console, payload, 10))
            ++sent;
        else
            exchange();
        assert(exchanges++ < 400);
    }
    for (unsigned i = 0; i < 20; ++i)
        exchange();
    assert(console.tx_count > 0);
    unsigned got = 0;
    while (got < 40) {
        while (take(&record, DL_USB_DATA))
            ++got;
        exchange();
    }

    /* Host input needs an open port and the current session. */
    dl_usb_record input = {.kind = DL_USB_DATA, .length = 1, .payload = {42}};
    assert(dl_bridge_usb_submit(1, &input)); /* port closed: dropped */
    exchange();
    exchange();
    assert(!dl_link_take(&console, payload, sizeof(payload)));
    dl_bridge_usb_connected(true);
    assert(dl_bridge_usb_submit(1, &input));
    exchange();
    exchange();
    assert(dl_link_take(&console, payload, sizeof(payload)) == 1 && payload[0] == 42);

    /* A new console session ends the old link and drops stale host input. */
    assert(dl_link_start(&console, 2));
    exchange();
    exchange();
    assert(take(&record, DL_USB_LINK) && record.payload[0] == 0 && link_session(&record) == 0);
    assert(take(&record, DL_USB_LINK) && record.payload[0] == 1 && link_session(&record) == 2);
    assert(dl_bridge_usb_submit(1, &input));
    exchange();
    exchange();
    assert(!dl_link_take(&console, payload, sizeof(payload)));
    assert(dl_bridge_usb_submit(2, &input));
    exchange();
    exchange();
    assert(dl_link_take(&console, payload, sizeof(payload)) == 1);

    /* Reconnecting the host drops input queued for the previous connection. */
    for (unsigned i = 0; i < 16; ++i)
        assert(dl_bridge_usb_submit(2, &input));
    assert(!dl_bridge_usb_submit(2, &input));
    dl_bridge_usb_connected(false);
    dl_bridge_usb_connected(true);
    exchange();
    exchange();
    unsigned delivered = 0;
    while (dl_link_take(&console, payload, sizeof(payload)))
        ++delivered;
    assert(delivered <= DL_LINK_SLOTS);

    uint32_t to_host, to_console;
    dl_bridge_stats(&to_host, &to_console);
    assert(to_host == 32 * DL_PAYLOAD_MAX + 40 * 10);
    puts("DevLink bridge tests passed");
}
