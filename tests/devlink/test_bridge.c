#undef NDEBUG
#include "bridge.h"
#include "devlink/frame.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

static void exchange(dl_frame *frame)
{
    uint8_t out[DL_FRAME_SIZE], in[DL_FRAME_SIZE];
    dl_bridge_sio_prepare(out);
    assert(dl_frame_encode(frame, DL_SIO_ID, in));
    dl_bridge_sio_complete(out, in);
}
static void flush(void) { uint8_t out[DL_FRAME_SIZE]; dl_bridge_sio_prepare(out); }
int main(void)
{
    dl_frame frame = {.type = DL_HELLO, .session = 1, .flags = DL_RX_READY};
    dl_usb_record r = {.kind = DL_USB_DATA, .length = 1, .payload = {42}}, out;
    uint32_t first;
    dl_bridge_init(); assert(!(dl_bridge_usb_state() & 1));
    dl_bridge_usb_connected(true); assert(!(dl_bridge_usb_state() & 1));
    exchange(&frame); first = dl_bridge_usb_state(); assert(first & 1);
    for (unsigned i = 0; i < 4; ++i) assert(dl_bridge_usb_submit(first, &r));
    assert(!dl_bridge_usb_submit(first, &r));
    frame.type = DL_DATA; frame.length = 1;
    for (unsigned i = 0; i < 5; ++i) {
        frame.sequence = i; frame.payload[0] = i;
        exchange(&frame);
    }
    flush();
    for (unsigned i = 0; i < 4; ++i) {
        assert(dl_bridge_usb_take(first, &out)); assert(out.payload[0] == i);
    }
    assert(!dl_bridge_usb_take(first, &out));
    flush(); assert(dl_bridge_usb_take(first, &out) && out.payload[0] == 4);
    {
        uint32_t to_host, to_console;
        dl_bridge_stats(&to_host, &to_console);
        assert(to_host == 5 && to_console >= 1 && to_console <= 4);
    }
    frame.type = DL_HELLO; frame.session = 2; frame.length = 0; frame.sequence = 0;
    exchange(&frame); assert((dl_bridge_usb_state() & 1) && dl_bridge_usb_state() != first);
    assert(!dl_bridge_usb_submit(first, &r));
    assert(!dl_bridge_usb_take(first, &out));
    assert(!dl_bridge_usb_take(dl_bridge_usb_state(), &out));
    first = dl_bridge_usb_state();
    dl_bridge_usb_connected(false); dl_bridge_usb_connected(true);
    assert(!(dl_bridge_usb_state() & 1));
    flush(); assert(!(dl_bridge_usb_state() & 1));
    exchange(&frame); assert((dl_bridge_usb_state() & 1) && dl_bridge_usb_state() != first);
    puts("DevLink bridge tests passed");
}
