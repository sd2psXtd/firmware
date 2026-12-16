#include "cdc.h"

#include "bridge.h"
#include "usb_session.h"
#include "settings.h"
#include "tusb.h"

#include <string.h>

/* CDC instance of the data port; instance 0 is the command port (stdio). */
#define DATA_PORT 1

/*
 * TTY output while no host holds the data port goes to a backlog and
 * reaches the host first once it opens the port, oldest first; when full the
 * oldest packets go. So the console never waits for a host, like a USB
 * Gecko. Link changes are not kept: a host gets the current link state when
 * it opens the port. One packet per 256-byte slot ([u8 length][payload]).
 *
 * The backlog lives in the PSRAM (8 MB, 32768 packets) where available,
 * one DMA transfer per slot (tiny or split transfers are avoided). Without
 * PSRAM, or after a PSRAM transfer stalled in this session, it keeps 32
 * packets in the borrowed card buffer (shared.h); a stall drops the packets
 * held in the PSRAM.
 */
#include "shared.h"

#define SLOT_SIZE 256u
#define RAM_SLOTS 32u
#define backlog_ram ((uint8_t (*)[SLOT_SIZE])(void *)(DL_SHARED + DL_SHARED_BACKLOG_OFFSET))
_Static_assert(RAM_SLOTS * SLOT_SIZE <= DL_SHARED_USED - DL_SHARED_BACKLOG_OFFSET, "backlog");
#if WITH_PSRAM
#include "psram/psram.h"
#define PSRAM_SLOTS ((8u << 20) / SLOT_SIZE)
#define PSRAM_TIMEOUT_US 2000u
#endif
static uint8_t slot_buffer[SLOT_SIZE] __attribute__((aligned(4)));
static bool backlog_psram;

static uint32_t backlog_slots(void) {
#if WITH_PSRAM
    if (backlog_psram)
        return PSRAM_SLOTS;
#endif
    return RAM_SLOTS;
}

static struct {
    bool connected;
    bool link_pending;       /* send the current link state next */
    bool up;                 /* last link state passed on */
    uint32_t session;
    uint16_t rx_max;
    uint32_t head, tail;     /* backlog packet counts, wrap at 2^32 */
    dl_usb_decoder decoder;
    dl_usb_record incoming;
    bool rx_pending;
    uint8_t write_buffer[DL_USB_RECORD_MAX];
    size_t written, length;
} cdc;

#if WITH_PSRAM
/* A stalled transfer was cancelled: continue in RAM without the PSRAM packets. */
static bool psram_transfer_done(void) {
    if (psram_finish_dma(PSRAM_TIMEOUT_US))
        return true;
    backlog_psram = false;
    cdc.head = cdc.tail = 0;
    return false;
}
#endif

static void backlog_put(const dl_usb_record *record) {
    if (!dl_bridge_replayable(record))
        return;
    slot_buffer[0] = (uint8_t)record->length;
    memcpy(slot_buffer + 1, record->payload, record->length);
    if (cdc.head - cdc.tail == backlog_slots())
        ++cdc.tail; /* drop the oldest packet */
#if WITH_PSRAM
    if (backlog_psram) {
        psram_write_dma((cdc.head % PSRAM_SLOTS) * SLOT_SIZE, slot_buffer, SLOT_SIZE, NULL);
        if (psram_transfer_done()) {
            ++cdc.head;
            return;
        }
    }
#endif
    memcpy(backlog_ram[cdc.head % RAM_SLOTS], slot_buffer, SLOT_SIZE);
    ++cdc.head;
}

static bool backlog_get(dl_usb_record *record) {
    if (cdc.head == cdc.tail)
        return false;
#if WITH_PSRAM
    if (backlog_psram) {
        psram_read_dma((cdc.tail % PSRAM_SLOTS) * SLOT_SIZE, slot_buffer, SLOT_SIZE, NULL);
        if (!psram_transfer_done())
            return false;
    } else
#endif
        memcpy(slot_buffer, backlog_ram[cdc.tail % RAM_SLOTS], SLOT_SIZE);
    ++cdc.tail;
    record->kind = DL_USB_DATA;
    record->length = slot_buffer[0];
    memcpy(record->payload, slot_buffer + 1, record->length);
    return true;
}

void devlink_cdc_init(void) {
    memset(&cdc, 0, sizeof(cdc));
#if WITH_PSRAM
    backlog_psram = true; /* tried again each session */
#endif
}

bool devlink_cdc_backlog_in_psram(void) {
    return backlog_psram;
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
    /* A blocked record, partial COBS packet or unread USB bytes must not
     * acquire the next session's identity, even when its ID is reused. */
    if (cdc.connected) {
        memset(&cdc.decoder, 0, sizeof(cdc.decoder));
        cdc.rx_pending = false;
        tud_cdc_n_read_flush(DATA_PORT);
    }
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
