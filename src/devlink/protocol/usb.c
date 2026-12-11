#include "devlink/usb.h"

#include <string.h>

static bool valid_record(uint8_t kind, const uint8_t *payload, size_t length)
{
    if (kind == DL_USB_LINK) {
        return length == DL_USB_LINK_SIZE && payload[0] <= 1;
    }
    return kind == DL_USB_DATA && length != 0 && length <= DL_PAYLOAD_SIZE;
}

size_t dl_usb_encode(const dl_usb_record *record, uint8_t out[DL_USB_RECORD_MAX])
{
    if (!valid_record(record->kind, record->payload, record->length)) {
        return 0;
    }
    uint8_t raw[DL_USB_RECORD_MAX - 2] = {record->kind, (uint8_t)record->length, 0};
    size_t checked = 3 + record->length;
    memcpy(raw + 3, record->payload, record->length);
    uint32_t crc = dl_crc32(raw, checked);
    for (unsigned i = 0; i < 4; ++i) {
        raw[checked + i] = (uint8_t)(crc >> (8 * i));
    }
    size_t code_index = 0;
    size_t written = 1;
    for (size_t i = 0; i < checked + 4; ++i) {
        if (raw[i]) {
            out[written++] = raw[i];
        } else {
            out[code_index] = (uint8_t)(written - code_index);
            code_index = written++;
        }
    }
    out[code_index] = (uint8_t)(written - code_index);
    out[written++] = 0;
    return written;
}

static bool decode(const uint8_t *encoded, size_t length, dl_usb_record *out)
{
    uint8_t raw[DL_USB_RECORD_MAX - 2];
    size_t read = 0;
    size_t written = 0;
    while (read < length) {
        uint8_t code = encoded[read++];
        size_t run = (size_t)code - 1;
        if (run > length - read || run > sizeof(raw) - written) {
            return false;
        }
        memcpy(raw + written, encoded + read, run);
        written += run;
        read += run;
        if (read < length) {
            if (written == sizeof(raw)) {
                return false;
            }
            raw[written++] = 0;
        }
    }
    if (written < 7 || raw[2] || written != (size_t)raw[1] + 7 ||
        !valid_record(raw[0], raw + 3, raw[1])) {
        return false;
    }
    uint32_t crc = dl_crc32(raw, written - 4);
    for (unsigned i = 0; i < 4; ++i) {
        if (raw[written - 4 + i] != (uint8_t)(crc >> (8 * i))) {
            return false;
        }
    }
    out->kind = raw[0];
    out->length = raw[1];
    memcpy(out->payload, raw + 3, out->length);
    return true;
}

enum dl_usb_result dl_usb_feed(dl_usb_decoder *decoder, uint8_t byte,
                               dl_usb_record *out)
{
    if (byte) {
        if (decoder->length == sizeof(decoder->encoded)) {
            decoder->discarding = true;
        }
        if (!decoder->discarding) {
            decoder->encoded[decoder->length++] = byte;
        }
        return DL_USB_MORE;
    }
    size_t length = decoder->length;
    bool discarded = decoder->discarding;
    decoder->length = 0;
    decoder->discarding = false;
    if (discarded) {
        return DL_USB_INVALID;
    }
    if (!length) {
        return DL_USB_MORE;
    }
    return decode(decoder->encoded, length, out) ? DL_USB_RECORD : DL_USB_INVALID;
}
