#undef NDEBUG
#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "bridge.h"
#include "cdc.h"
#include "devlink/link.h"
#include "usb_session.h"
#include "settings.h"
#include "tusb.h"

static int profile = USB_MODE_UART;
static bool dtr;
static unsigned cleared;
static dl_usb_record received[256];
static size_t received_count;
static dl_usb_decoder host_decoder;
static uint8_t input[DL_USB_RECORD_MAX];
static size_t input_offset, input_length;

int usb_session_get_mode(void) {
    return profile;
}

#if WITH_PSRAM
#include "psram/psram.h"
static uint8_t psram_memory[256 * 256];
static bool psram_stall;
static unsigned psram_aborts;

void psram_write_dma(uint32_t addr, void *buffer, size_t size, void (*cb)(void)) {
    assert(!cb && addr + size <= sizeof(psram_memory));
    if (!psram_stall)
        memcpy(psram_memory + addr, buffer, size);
}

void psram_read_dma(uint32_t addr, void *buffer, size_t size, void (*cb)(void)) {
    assert(!cb && addr + size <= sizeof(psram_memory));
    if (!psram_stall)
        memcpy(buffer, psram_memory + addr, size);
}

bool psram_finish_dma(uint32_t timeout_us) {
    (void)timeout_us;
    psram_aborts += psram_stall;
    return !psram_stall;
}
#endif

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
    /* The write stub takes one byte per call. */
    for (unsigned i = 0; i < 256 * DL_USB_RECORD_MAX; ++i)
        devlink_cdc_task();
}

static void exchange(dl_link *launcher) {
    uint8_t out[DL_FRAME_MAX] = {0}, in[DL_FRAME_MAX] = {0};
    size_t in_length = dl_bridge_sio_prepare(in);
    size_t out_length = dl_link_prepare(launcher, out);
    size_t length = in_length > out_length ? in_length : out_length;
    dl_bridge_sio_complete(in, out, length);
    (void)dl_link_complete(launcher, out, in, length);
}

static void exchanges(dl_link *launcher, unsigned count) {
    while (count--)
        exchange(launcher);
}

static void check_link(size_t index, bool up, uint32_t session) {
    assert(received_count > index && received[index].kind == DL_USB_LINK);
    assert(received[index].length == DL_USB_LINK_SIZE && received[index].payload[0] == up);
    uint32_t value = 0;
    for (unsigned i = 0; i < 4; ++i)
        value |= (uint32_t)received[index].payload[1 + i] << (8 * i);
    assert(value == session);
}

static void console_say(dl_link *launcher, uint8_t tag, size_t length) {
    uint8_t data[DL_PAYLOAD_MAX];
    memset(data, tag, sizeof(data));
    while (!dl_link_queue(launcher, data, length))
        exchange(launcher);
    exchanges(launcher, 3);
}

static void console_tty(dl_link *launcher, uint8_t tag) {
    uint8_t data[DL_PAYLOAD_MAX] = {0, 2, 2}; /* TTY_OUT event */
    data[12] = tag;
    while (!dl_link_queue(launcher, data, sizeof(data)))
        exchange(launcher);
    exchanges(launcher, 3);
}

static void host_send(uint8_t value) {
    dl_usb_record request = {.kind = DL_USB_DATA, .length = 1, .payload = {value}};
    input_length = dl_usb_encode(&request, input);
    input_offset = 0;
}

int main(void) {
    dl_bridge_init();
    devlink_cdc_init();
    tud_cdc_line_state_cb(0, true, false);
    assert(cleared == 0); /* Ordinary console CDC does not touch DevLink. */
    profile = USB_MODE_DEVLINK;
    tud_cdc_line_state_cb(0, true, false);
    assert(cleared == 0); /* The command port stays separate in DevLink Mode. */

    /* No host: the console links and talks; its output is kept. */
    static dl_link launcher;
    dl_link_init(&launcher, DL_INITIATOR);
    assert(dl_link_start(&launcher, 20));
    exchanges(&launcher, 3);
    assert(launcher.active);
    /* Orphan GET_STATUS response and malformed records never enter the backlog. */
    uint8_t old[] = {3, 0, 1, 0, 1, 0, 0, 0, 0, 0, 0, 0};
    assert(dl_link_queue(&launcher, old, sizeof(old)));
    console_say(&launcher, 1, 3);
    drain();
    assert(devlink_cdc_backlog() == 0);
    for (uint8_t i = 1; i <= 3; ++i) {
        console_tty(&launcher, i);
        drain();
    }
    assert(devlink_cdc_backlog() == 3);

    /* More transactional traffic arrives behind TTY output. Restart before
       opening the port: only current LINK and the three TTY events survive. */
    assert(dl_link_queue(&launcher, old, sizeof(old)));
    exchanges(&launcher, 3);
    assert(dl_link_start(&launcher, 21));
    exchanges(&launcher, 3);

    /* A host connects: current link state, then the kept output. */
    dtr = true;
    tud_cdc_line_state_cb(1, true, false);
    drain();
    assert(received_count == 4);
    check_link(0, true, 21);
    for (uint8_t i = 1; i <= 3; ++i)
        assert(received[i].kind == DL_USB_DATA && received[i].payload[12] == i);
    assert(devlink_cdc_backlog() == 0);

    /* Request and response. */
    host_send(0x42);
    drain();
    exchanges(&launcher, 3);
    uint8_t data[DL_PAYLOAD_MAX];
    assert(dl_link_take(&launcher, data, sizeof(data)) == 1 && data[0] == 0x42);
    console_say(&launcher, 0x43, 1);
    drain();
    assert(received_count == 5 && received[4].payload[0] == 0x43);

    /* The USB port stays open across console link down and link up. */
    assert(dl_link_start(&launcher, 22));
    exchanges(&launcher, 3);
    drain();
    assert(received_count == 7);
    check_link(5, false, 0);
    check_link(6, true, 22);
    host_send(0x44);
    drain();
    exchanges(&launcher, 3);
    assert(dl_link_take(&launcher, data, sizeof(data)) == 1 && data[0] == 0x44);

    /* Hold a complete record behind a full queue through a restart. */
    for (int i = 0; i < 17; ++i) {
        host_send(0x55);
        drain();
    }
    dl_link_init(&launcher, DL_INITIATOR);
    assert(dl_link_start(&launcher, 22));
    exchanges(&launcher, 3);
    drain();
    exchanges(&launcher, 4);
    assert(!dl_link_take(&launcher, data, sizeof(data)));
    check_link(7, false, 0);
    check_link(8, true, 22);

    /* A COBS record split across a session boundary cannot be completed
       by the trailing delimiter after the new session is announced. */
    host_send(0x56);
    --input_length;
    drain();
    assert(dl_link_start(&launcher, 23));
    exchanges(&launcher, 3);
    drain();
    ++input_length;
    drain();
    exchanges(&launcher, 3);
    assert(!dl_link_take(&launcher, data, sizeof(data)));
    host_send(0x57);
    drain();
    exchanges(&launcher, 3);
    assert(dl_link_take(&launcher, data, sizeof(data)) == 1 && data[0] == 0x57);

    /* Disconnect: output piles up beyond the backlog; the oldest go. */
    dtr = false;
    tud_umount_cb();
    received_count = 0;
    for (unsigned i = 0; i < 200; ++i) {
        console_tty(&launcher, (uint8_t)i);
        drain();
    }
#if WITH_PSRAM
    const size_t capacity = 200; /* PSRAM backlog: all of it */
#else
    const size_t capacity = 32; /* RAM backlog: 32 packets */
#endif
    assert(devlink_cdc_backlog() == capacity);
    dtr = true;
    tud_cdc_line_state_cb(1, true, false);
    drain();
    check_link(0, true, 23);
    size_t kept = received_count - 1;
    assert(kept == capacity);
    for (size_t i = 0; i < kept; ++i)
        assert(received[1 + i].payload[12] == (uint8_t)(200 - kept + i));

#if WITH_PSRAM
    /* A stalled PSRAM transfer is cancelled; the backlog continues in RAM
       without the packets held in the PSRAM, and without a reboot. */
    assert(devlink_cdc_backlog_in_psram());
    dtr = false;
    tud_umount_cb();
    received_count = 0;
    for (uint8_t i = 0; i < 5; ++i) {
        console_tty(&launcher, i);
        drain();
    }
    assert(devlink_cdc_backlog() == 5);
    psram_stall = true;
    console_tty(&launcher, 0x50);
    drain();
    psram_stall = false;
    assert(psram_aborts == 1 && !devlink_cdc_backlog_in_psram() && devlink_cdc_backlog() == 1);
    for (unsigned i = 0; i < 40; ++i) {
        console_tty(&launcher, (uint8_t)(0x60 + i));
        drain();
    }
    assert(psram_aborts == 1 && devlink_cdc_backlog() == 32);
    dtr = true;
    tud_cdc_line_state_cb(1, true, false);
    drain();
    assert(received_count == 33 && received[1].payload[12] == 0x60 + 8);
    devlink_cdc_init(); /* the next session tries the PSRAM again */
    assert(devlink_cdc_backlog_in_psram());
#endif
    puts("DevLink CDC tests passed");
}
