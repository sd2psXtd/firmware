#ifndef DEVLINK_FRAME_H
#define DEVLINK_FRAME_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/*
 * One SIO frame: prefix, 16-byte header, 0-235 payload bytes, CRC-32 over
 * header and payload. Frames have variable length. An exchange clocks
 * max(console frame, adapter frame) bytes on PS1 (both sides learn the
 * peer length from bytes 13-14) and DL_FRAME_MAX bytes on PS2. Bytes after
 * a frame's CRC are padding and are ignored.
 */
enum {
    DL_HEADER_SIZE = 17,              /* prefix + header */
    DL_CRC_SIZE = 4,
    DL_FRAME_OVERHEAD = DL_HEADER_SIZE + DL_CRC_SIZE,
    DL_FRAME_MAX = 256,
    DL_PAYLOAD_MAX = DL_FRAME_MAX - DL_FRAME_OVERHEAD, /* 235 */
    DL_PAYLOAD_SIZE = DL_PAYLOAD_MAX,
    DL_LENGTH_OFFSET = 13,            /* u16 payload length, known after 15 bytes */
    DL_LENGTH_KNOWN = DL_LENGTH_OFFSET + 2,
    DL_SIO_ID = 0x8d,
    DL_TURNAROUND = 0xff,
    DL_VERSION = 1,
    DL_ACK_VALID = 1,
    DL_HELLO_PAYLOAD = 2,             /* u16 receive limit */
};

enum dl_frame_type { DL_IDLE, DL_HELLO, DL_DATA, DL_ACK, DL_RESET };

typedef struct {
    uint8_t type;
    uint32_t session;
    uint16_t sequence;
    uint16_t acknowledgement; /* last in-order sequence stored, with DL_ACK_VALID */
    uint16_t length;
    uint8_t flags;
    uint8_t window;           /* frames the sender can accept after acknowledgement */
    uint8_t payload[DL_PAYLOAD_MAX];
} dl_frame;

/* Pass zero for the first chunk, or a previous return value to continue. */
uint32_t dl_crc32_update(uint32_t crc, const void *data, size_t length);
uint32_t dl_crc32(const void *data, size_t length);
/* Returns the frame length (DL_FRAME_OVERHEAD + payload), 0 if invalid.
 * Nothing after the CRC is written. */
size_t dl_frame_encode(const dl_frame *frame, uint8_t prefix, uint8_t out[DL_FRAME_MAX]);
/* Frame length announced by the first `available` bytes of a frame, or 0
 * while fewer than DL_LENGTH_KNOWN bytes are known or the header is
 * implausible. A transport uses it to size the exchange. */
size_t dl_frame_peek_length(const uint8_t *in, size_t available);
/* Exchange length for two frames: the longer one (PS1 transports). */
size_t dl_exchange_length(size_t own_length, const uint8_t *peer, size_t peer_available);
/* `available` is the number of bytes exchanged; bytes after the frame are
 * ignored. The prefix is outside the CRC and is checked by the transport. */
bool dl_frame_decode(dl_frame *frame, const uint8_t *in, size_t available);

#endif
