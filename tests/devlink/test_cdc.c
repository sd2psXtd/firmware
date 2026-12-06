#undef NDEBUG
#include <assert.h>
#include <string.h>

#include "bridge.h"
#include "cdc.h"
#include "devlink/link.h"
#include "mca_device.h"
#include "settings.h"
#include "tusb.h"

static int profile = USB_MODE_UART;
static bool dtr;
static unsigned cleared;
static dl_usb_record received[8];
static size_t received_count;
static dl_usb_decoder host_decoder;
static uint8_t input[DL_USB_RECORD_MAX];
static size_t input_offset, input_length;

int usb_session_get_mode(void) {
    return profile;
}

bool tud_cdc_n_connected(uint8_t interface) {
    assert(interface == 1);
    return dtr;
}

void tud_cdc_n_read_flush(uint8_t interface) {
    assert(interface == 1);
    input_offset = input_length;
}

bool tud_cdc_n_write_clear(uint8_t interface) {
    assert(interface == 1);
    ++cleared;
    return true;
}

uint32_t tud_cdc_n_read(uint8_t interface, void *buffer, uint32_t length) {
    assert(interface == 1 && length == 1);
    if (input_offset == input_length)
        return 0;
    *(uint8_t *)buffer = input[input_offset++];
    return 1;
}

uint32_t tud_cdc_n_write(uint8_t interface, const void *buffer, uint32_t length) {
    assert(interface == 1);
    if (!length)
        return 0;
    assert(received_count < sizeof(received) / sizeof(*received));
    if (dl_usb_feed(&host_decoder, *(const uint8_t *)buffer, &received[received_count]) == DL_USB_RECORD)
        ++received_count;
    return 1; /* Force every record across multiple flushes. */
}

uint32_t tud_cdc_n_write_flush(uint8_t interface) {
    assert(interface == 1);
    return 1;
}

static void drain(void) {
    for (unsigned i = 0; i < 2 * DL_USB_RECORD_MAX; ++i)
        devlink_cdc_task();
}

static void exchange(dl_link *launcher) {
    uint8_t out[DL_FRAME_SIZE], in[DL_FRAME_SIZE];
    dl_bridge_sio_prepare(in);
    assert(dl_link_prepare(launcher, out));
    dl_bridge_sio_complete(in, out);
    (void)dl_link_complete(launcher, out, in);
}

static void check_link(size_t index, bool up) {
    assert(received_count > index && received[index].kind == DL_USB_LINK);
    assert(received[index].length == 1 && received[index].payload[0] == up);
}

int main(void) {
    dl_bridge_init();
    devlink_cdc_init();
    tud_cdc_line_state_cb(0, true, false);
    assert(cleared == 0); /* Ordinary console CDC does not touch DevLink. */

    profile = USB_MODE_DEVLINK;
    tud_cdc_line_state_cb(0, true, false);
    assert(cleared == 0); /* The command port stays separate in DevLink Mode. */
    dtr = true;
    tud_cdc_line_state_cb(1, true, false);
    drain();
    check_link(0, false);

    dl_link launcher;
    dl_link_init(&launcher, DL_INITIATOR);
    assert(dl_link_start(&launcher, 21));
    exchange(&launcher);
    exchange(&launcher);
    drain();
    assert(launcher.active && received_count == 2);
    check_link(1, true);

    dl_usb_record request = {.kind = DL_USB_DATA, .length = 1, .payload = {0x42}};
    input_length = dl_usb_encode(&request, input);
    input_offset = 0;
    drain();
    exchange(&launcher);
    exchange(&launcher);
    uint8_t data[DL_PAYLOAD_SIZE];
    assert(dl_link_take(&launcher, data, sizeof(data)) == 1 && data[0] == 0x42);
    assert(dl_link_queue(&launcher, data, 1));
    exchange(&launcher);
    exchange(&launcher);
    drain();
    assert(received_count == 3 && received[2].kind == DL_USB_DATA && received[2].payload[0] == 0x42);

    /* A replacement HELLO retires this USB connection. Even if the new
       console link is already ready, it needs a new USB connection. */
    assert(dl_link_start(&launcher, 22));
    exchange(&launcher);
    exchange(&launcher);
    input_offset = 0;
    drain();
    assert(received_count == 4);
    check_link(3, false);
    exchange(&launcher);
    assert(dl_link_take(&launcher, data, sizeof(data)) == 0);

    dtr = false;
    tud_umount_cb();
    dtr = true;
    tud_cdc_line_state_cb(1, true, false);
    drain();
    check_link(4, false);
    assert(dl_link_start(&launcher, 23));
    exchange(&launcher);
    exchange(&launcher);
    drain();
    assert(launcher.active && received_count == 6);
    check_link(5, true);
}
