#ifndef DEVLINK_USB_H
#define DEVLINK_USB_H

#include "devlink/frame.h"

/* DATA: one application packet. LINK (adapter to host): u8 state (0 down,
 * 1 up), u32 console session, u16 console receive limit; sent on every
 * change of link state or session, and first after the host opens the port. */
enum dl_usb_kind { DL_USB_DATA = 1, DL_USB_LINK = 2 };
enum { DL_USB_LINK_SIZE = 7, DL_USB_RECORD_MAX = DL_PAYLOAD_SIZE + 9 };
enum dl_usb_result { DL_USB_MORE, DL_USB_RECORD, DL_USB_INVALID };

typedef struct {
    uint8_t kind;
    size_t length;
    uint8_t payload[DL_PAYLOAD_SIZE];
} dl_usb_record;

typedef struct {
    size_t length;
    bool discarding;
    uint8_t encoded[DL_USB_RECORD_MAX - 1];
} dl_usb_decoder;

/* A zero-initialized decoder starts at a record boundary. */
size_t dl_usb_encode(const dl_usb_record *record, uint8_t out[DL_USB_RECORD_MAX]);
enum dl_usb_result dl_usb_feed(dl_usb_decoder *decoder, uint8_t byte,
                               dl_usb_record *out);

#endif
