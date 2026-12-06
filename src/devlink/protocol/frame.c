#include "devlink/frame.h"

#include <string.h>

static uint16_t read16(const uint8_t *p)
{
    return (uint16_t)(p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t read32(const uint8_t *p)
{
    return read16(p) | ((uint32_t)read16(p + 2) << 16);
}

static void write16(uint8_t *p, uint16_t value)
{
    p[0] = (uint8_t)value;
    p[1] = (uint8_t)(value >> 8);
}

static void write32(uint8_t *p, uint32_t value)
{
    write16(p, (uint16_t)value);
    write16(p + 2, (uint16_t)(value >> 16));
}

uint32_t dl_crc32_update(uint32_t crc, const void *data, size_t length)
{
    const uint8_t *bytes = data;
    crc = ~crc;
    for (size_t i = 0; i < length; ++i) {
        crc ^= bytes[i];
        for (unsigned bit = 0; bit < 8; ++bit) {
            uint32_t mask = 0u - (crc & 1u);
            crc = (crc >> 1) ^ (UINT32_C(0xedb88320) & mask);
        }
    }
    return ~crc;
}

uint32_t dl_crc32(const void *data, size_t length)
{
    return dl_crc32_update(0, data, length);
}

static bool valid_header(const dl_frame *frame)
{
    if (frame->type > DL_RESET || frame->length > DL_PAYLOAD_SIZE ||
        (frame->flags & ~(DL_ACK_VALID | DL_RX_READY)) ||
        (!(frame->flags & DL_ACK_VALID) && frame->acknowledgement != 0)) {
        return false;
    }
    if (frame->type == DL_DATA) {
        return frame->session != 0 && frame->length != 0;
    }
    if (frame->length != 0 || frame->sequence != 0) {
        return false;
    }
    if (frame->type == DL_IDLE && frame->session == 0) {
        return frame->flags == 0;
    }
    if (frame->type == DL_HELLO || frame->type == DL_RESET) {
        return frame->session != 0 && !(frame->flags & DL_ACK_VALID) &&
               (frame->type != DL_RESET || frame->flags == 0);
    }
    return frame->session != 0 &&
           (frame->type != DL_ACK || (frame->flags & DL_ACK_VALID));
}

bool dl_frame_encode(const dl_frame *frame, uint8_t prefix,
                     uint8_t out[DL_FRAME_SIZE])
{
    if (!valid_header(frame)) {
        return false;
    }
    memset(out, 0, DL_FRAME_SIZE);
    out[0] = prefix;
    out[1] = 'D';
    out[2] = 'L';
    out[3] = DL_VERSION;
    out[4] = frame->type;
    write32(out + 5, frame->session);
    write16(out + 9, frame->sequence);
    write16(out + 11, frame->acknowledgement);
    write16(out + 13, frame->length);
    write16(out + 15, frame->flags);
    memcpy(out + 17, frame->payload, frame->length);
    write32(out + 124, dl_crc32(out + 1, 123));
    return true;
}

bool dl_frame_decode(dl_frame *frame, const uint8_t *in, size_t length)
{
    if (length != DL_FRAME_SIZE || in[1] != 'D' || in[2] != 'L' ||
        in[3] != DL_VERSION || read32(in + 124) != dl_crc32(in + 1, 123)) {
        return false;
    }
    dl_frame decoded = {
        .type = in[4],
        .session = read32(in + 5),
        .sequence = read16(in + 9),
        .acknowledgement = read16(in + 11),
        .length = read16(in + 13),
        .flags = read16(in + 15),
    };
    if (!valid_header(&decoded)) {
        return false;
    }
    for (size_t i = 17 + decoded.length; i < 124; ++i) {
        if (in[i] != 0) {
            return false;
        }
    }
    memcpy(decoded.payload, in + 17, decoded.length);
    *frame = decoded;
    return true;
}
