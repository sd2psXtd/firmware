#ifndef DEVLINK_FRAME_H
#define DEVLINK_FRAME_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum {
    DL_FRAME_SIZE = 128,
    DL_PAYLOAD_SIZE = 107,
    DL_SIO_ID = 0x8d,
    DL_TURNAROUND = 0xff,
    DL_VERSION = 1,
    DL_ACK_VALID = 1,
    DL_RX_READY = 2,
};

enum dl_frame_type { DL_IDLE, DL_HELLO, DL_DATA, DL_ACK, DL_RESET };

typedef struct {
    uint8_t type;
    uint32_t session;
    uint16_t sequence;
    uint16_t acknowledgement;
    uint16_t length;
    uint16_t flags;
    uint8_t payload[DL_PAYLOAD_SIZE];
} dl_frame;

/* Pass zero for the first chunk, or a previous return value to continue. */
uint32_t dl_crc32_update(uint32_t crc, const void *data, size_t length);
uint32_t dl_crc32(const void *data, size_t length);
bool dl_frame_encode(const dl_frame *frame, uint8_t prefix,
                     uint8_t out[DL_FRAME_SIZE]);
/* Prefix is carried outside the CRC and is checked by the transport. */
bool dl_frame_decode(dl_frame *frame, const uint8_t *in, size_t length);

#endif
