#include "cdc.h"

#include "bridge.h"
#include "mca_device.h"
#include "settings.h"
#include "tusb.h"

#include <string.h>

/* CDC instance of the data port; instance 0 is the command port (stdio). */
#define DATA_PORT 1

/*
 * Console output while no host holds the data port goes to a backlog and
 * reaches the host first once it opens the port, oldest first; when full the
 * oldest packets go. So the console never waits for a host, like a USB
 * Gecko. Link changes are not kept: a host gets the current link state when
 * it opens the port. One packet per 256-byte slot ([u8 length][payload]).
 *
 * The backlog lives in the PSRAM (8 MB, 32768 packets) where available,
 * one DMA transfer per slot (tiny or split transfers are avoided); a PSRAM
 * transfer that does not complete ends the backlog. Builds without PSRAM
 * keep 32 packets in the borrowed card buffer (shared.h).
 */
#include "shared.h"

#define SLOT_SIZE 256u
#if WITH_PSRAM
#define RAM_SLOTS 0u  /* no RAM fallback: a PSRAM failure ends the backlog */
#else
#define RAM_SLOTS 32u /* in the borrowed card buffer */
#define backlog_ram ((uint8_t (*)[SLOT_SIZE])(void *)(DL_SHARED + DL_SHARED_BACKLOG_OFFSET))
_Static_assert(RAM_SLOTS * SLOT_SIZE <= DL_SHARED_USED - DL_SHARED_BACKLOG_OFFSET, "backlog");
#endif
static uint8_t slot_buffer[SLOT_SIZE] __attribute__((aligned(4)));

#if WITH_PSRAM
#include "psram/psram.h"
#define PSRAM_SLOTS ((8u << 20) / SLOT_SIZE)
#define PSRAM_TIMEOUT_US 2000u

static bool psram_finish(void) {
    return psram_wait_for_dma_timeout(PSRAM_TIMEOUT_US);
}
#endif

static struct {
    bool psram;
    uint32_t slots;
} store = {false, RAM_SLOTS};

static void store_init(void) {
#if WITH_PSRAM
    store.psram = true;
    store.slots = PSRAM_SLOTS;
#else
    store.psram = false;
    store.slots = RAM_SLOTS;
#endif
}

static bool slot_write(uint32_t slot, const uint8_t *data) {
#if WITH_PSRAM
    if (!store.psram)
        return false;
    psram_write_dma(slot * SLOT_SIZE, (void *)data, SLOT_SIZE, NULL);
    return psram_finish();
#else
    memcpy(backlog_ram[slot], data, SLOT_SIZE);
    return true;
#endif
}

static bool slot_read(uint32_t slot, uint8_t *data) {
#if WITH_PSRAM
    if (!store.psram)
        return false;
    psram_read_dma(slot * SLOT_SIZE, data, SLOT_SIZE, NULL);
    return psram_finish();
#else
    memcpy(data, backlog_ram[slot], SLOT_SIZE);
    return true;
#endif
}

static struct {
    bool connected;
    bool link_pending;       /* send the current link state next */
    bool up;                 /* last link state passed on */
    uint32_t session;
    uint16_t rx_max;
    uint32_t head, tail;     /* backlog packet counts, wrap at 2^32 */
    uint32_t dropped;        /* backlog packets dropped (full or lost) */
    dl_usb_decoder decoder;
    dl_usb_record incoming;
    bool rx_pending;
    uint8_t write_buffer[DL_USB_RECORD_MAX];
    size_t written, length;
} cdc;

/* A PSRAM failure empties and ends the backlog. */
static void store_failed(void) {
    cdc.dropped += cdc.head - cdc.tail;
    cdc.head = cdc.tail = 0;
    store.psram = false;
    store.slots = RAM_SLOTS;
}

static void backlog_put(const dl_usb_record *record) {
    if (!store.slots) {
        ++cdc.dropped;
        return;
    }
    if (cdc.head - cdc.tail == store.slots) {
        ++cdc.tail; /* drop the oldest packet */
        ++cdc.dropped;
    }
    slot_buffer[0] = (uint8_t)record->length;
    memcpy(slot_buffer + 1, record->payload, record->length);
    if (!slot_write(cdc.head % store.slots, slot_buffer)) {
        store_failed();
        ++cdc.dropped;
        return;
    }
    ++cdc.head;
}

static bool backlog_get(dl_usb_record *record) {
    if (cdc.head == cdc.tail)
        return false;
    if (!slot_read(cdc.tail % store.slots, slot_buffer)) {
        store_failed();
        return false;
    }
    ++cdc.tail;
    record->kind = DL_USB_DATA;
    record->length = slot_buffer[0];
    memcpy(record->payload, slot_buffer + 1, record->length);
    return true;
}

void devlink_cdc_init(void) {
    memset(&cdc, 0, sizeof(cdc));
    store_init();
}

static void set_connected(bool connected) {
    if (connected == cdc.connected)
        return;
    cdc.connected = connected;
    dl_bridge_usb_connected(connected);
    memset(&cdc.decoder, 0, sizeof(cdc.decoder));
    cdc.rx_pending = false;
    cdc.written = cdc.length = 0;
    cdc.link_pending = connected;
    tud_cdc_n_read_flush(DATA_PORT);
    (void)tud_cdc_n_write_clear(DATA_PORT);
}

bool devlink_cdc_port_open(void) {
    return cdc.connected;
}

uint32_t devlink_cdc_backlog(void) {
    return cdc.head - cdc.tail; /* packets */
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

static void note_link(const dl_usb_record *record) {
    cdc.up = record->payload[0] != 0;
    cdc.session = 0;
    for (unsigned i = 0; i < 4; ++i)
        cdc.session |= (uint32_t)record->payload[1 + i] << (8 * i);
    cdc.rx_max = (uint16_t)(record->payload[5] | record->payload[6] << 8);
}

/* While the port is closed: console packets to the backlog, link state kept. */
static void collect(void) {
    dl_usb_record record;
    while (dl_bridge_usb_take(&record)) {
        if (record.kind == DL_USB_LINK)
            note_link(&record);
        else
            backlog_put(&record);
    }
}

/* Host -> console, as far as the bridge has room. */
static void receive_records(void) {
    for (unsigned i = 0; i < DL_USB_RECORD_MAX * 4; ++i) {
        if (cdc.rx_pending) {
            if (!dl_bridge_usb_submit(cdc.up ? cdc.session : 0, &cdc.incoming))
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

/* The next record for the host: the link state on connect, then the backlog,
   then live records. */
static bool next_record(dl_usb_record *record) {
    if (cdc.link_pending) {
        /* Everything older than the current state goes to the backlog first. */
        collect();
        dl_bridge_link_record(record, cdc.up, cdc.up ? cdc.session : 0, cdc.rx_max);
        cdc.link_pending = false;
        return true;
    }
    if (backlog_get(record))
        return true;
    if (!dl_bridge_usb_take(record))
        return false;
    if (record->kind == DL_USB_LINK)
        note_link(record);
    return true;
}

/* Console -> host; whole records only, resumed after partial writes. */
static void send_records(void) {
    for (;;) {
        if (cdc.written == cdc.length) {
            dl_usb_record record;
            if (!next_record(&record))
                break;
            cdc.length = dl_usb_encode(&record, cdc.write_buffer);
            cdc.written = 0;
            if (!cdc.length)
                continue;
        }
        uint32_t n = tud_cdc_n_write(DATA_PORT, cdc.write_buffer + cdc.written,
                                     (uint32_t)(cdc.length - cdc.written));
        cdc.written += n;
        if (cdc.written != cdc.length)
            break; /* the USB buffer is full */
    }
    (void)tud_cdc_n_write_flush(DATA_PORT);
}

void devlink_cdc_task(void) {
    set_connected(tud_cdc_n_connected(DATA_PORT));
    if (!cdc.connected) {
        collect();
        return;
    }
    send_records();
    receive_records();
}
