#include "cdc.h"

#include "bridge.h"
#include "mca_device.h"
#include "settings.h"
#include "tusb.h"

#include <string.h>

/* CDC instance of the data port; instance 0 is the command port (stdio). */
#define DATA_PORT 1

static struct {
    bool connected, rx_pending, status_pending, announced_up, terminal;
    uint32_t state;
    dl_usb_decoder decoder;
    dl_usb_record incoming;
    uint8_t write_buffer[DL_USB_RECORD_MAX];
    size_t written, length;
} cdc;

void devlink_cdc_init(void) {
    memset(&cdc, 0, sizeof(cdc));
}

static void set_connected(bool connected) {
    if (connected == cdc.connected)
        return;
    devlink_cdc_init();
    cdc.connected = connected;
    cdc.status_pending = true;
    dl_bridge_usb_connected(connected);
    tud_cdc_n_read_flush(DATA_PORT);
    (void)tud_cdc_n_write_clear(DATA_PORT);
}

bool devlink_cdc_port_open(void) {
    return cdc.connected;
}

void devlink_cdc_stop(void) {
    set_connected(false);
}

void tud_cdc_line_state_cb(uint8_t itf, bool dtr, bool rts) {
    (void)rts;
    if (itf == DATA_PORT && usb_session_get_mode() == USB_MODE_DEVLINK)
        set_connected(dtr);
}

void tud_umount_cb(void) {
    if (usb_session_get_mode() == USB_MODE_DEVLINK)
        devlink_cdc_stop();
}

static void receive_records(void) {
    if (cdc.terminal || !cdc.announced_up || !(cdc.state & 1u)) {
        tud_cdc_n_read_flush(DATA_PORT);
        return;
    }
    for (unsigned i = 0; i < DL_USB_RECORD_MAX; ++i) {
        if (cdc.rx_pending) {
            if (!dl_bridge_usb_submit(cdc.state, &cdc.incoming))
                return;
            cdc.rx_pending = false;
        }
        uint8_t byte;
        if (!tud_cdc_n_read(DATA_PORT, &byte, 1))
            return;
        cdc.rx_pending = dl_usb_feed(&cdc.decoder, byte, &cdc.incoming) == DL_USB_RECORD &&
                         cdc.incoming.kind == DL_USB_DATA;
    }
}

static void observe_state(void) {
    uint32_t state = dl_bridge_usb_state();
    if (state == cdc.state)
        return;
    cdc.state = state;
    if (cdc.terminal)
        return;

    if (cdc.announced_up) {
        /* A host that opened this session may still have queued requests.
           Close its logical connection until DTR drops and rises again. */
        cdc.terminal = true;
        tud_cdc_n_read_flush(DATA_PORT);
        (void)tud_cdc_n_write_clear(DATA_PORT);
        cdc.write_buffer[0] = 0; /* Resynchronize after a partial record. */
        cdc.written = 0;
        cdc.length = 1;
    }
    cdc.status_pending = true;
    memset(&cdc.decoder, 0, sizeof(cdc.decoder));
    cdc.rx_pending = false;
}

static void send_records(void) {
    if (cdc.written == cdc.length) {
        dl_usb_record record = {0};
        if (cdc.status_pending) {
            bool up = !cdc.terminal && (cdc.state & 1u) != 0;
            record.kind = DL_USB_LINK;
            record.length = 1;
            record.payload[0] = up;
            cdc.status_pending = false;
            cdc.announced_up = up;
        } else {
            if (cdc.terminal) {
                while (dl_bridge_usb_take(cdc.state, &record)) {}
                return;
            }
            if (!dl_bridge_usb_take(cdc.state, &record))
                return;
        }
        cdc.length = dl_usb_encode(&record, cdc.write_buffer);
        cdc.written = 0;
    }
    cdc.written += tud_cdc_n_write(DATA_PORT, cdc.write_buffer + cdc.written,
                                  (uint32_t)(cdc.length - cdc.written));
    (void)tud_cdc_n_write_flush(DATA_PORT);
}

void devlink_cdc_task(void) {
    set_connected(tud_cdc_n_connected(DATA_PORT));
    if (!cdc.connected)
        return;
    observe_state();
    send_records();
    receive_records();
}
