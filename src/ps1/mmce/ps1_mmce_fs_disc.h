#pragma once

/* PS1 MMCE FS disc image commands, experimental (ps1-mmce/doc/ps1-mmce-disc.md): a
   single-file image (ps1-mmce/doc/ps1-mmce-image.md) mounted for
   sector-addressed reads; CUE/BIN is not mounted. Core 0 owns
   mount/unmount and sector production; Core 1 reads the TOC only while no
   operation is outstanding. One disc may be mounted at a time. */

#include <stdbool.h>
#include <stdint.h>

#include "ps1_mmce_fs.h"

#define PS1_MMCE_FS_DISC_FORMAT_DATA       0x00U /* 2048 user data */
#define PS1_MMCE_FS_DISC_FORMAT_RAW_NOSYNC 0x01U /* 2340, bytes 12..2351 */
#define PS1_MMCE_FS_DISC_FORMAT_RAW        0x02U /* 2352 */
#define PS1_MMCE_FS_DISC_FORMAT_FORM2      0x03U /* 2328, bytes 24..2351 */

/* Bytes per sector for a format, 0 if the format is unknown. */
uint16_t ps1_mmce_fs_disc_format_size(uint8_t format);

/* Core 0. Once at boot. */
void ps1_mmce_fs_disc_init(void);

#define PS1_MMCE_FS_DISC_PATH_MAX 256U

/* Core 0. Check the image at the physical path and mount it (UNSUPPORTED:
   not an image or an unknown version; INVALID: damaged). */
ps1_mmce_fs_result_t ps1_mmce_fs_disc_mount(const char* physical);
void ps1_mmce_fs_disc_unmount(void);

/* Core 0. Prepare a sector stream (lba, count sectors, format) and fill one
   ring block. Returns the number of bytes copied into block (<= capacity);
   *result becomes non-OK when the stream must stop early. */
ps1_mmce_fs_result_t ps1_mmce_fs_disc_begin(uint32_t lba, uint32_t count, uint8_t format);
uint16_t ps1_mmce_fs_disc_fill(uint8_t* block, uint16_t capacity, uint32_t stream_offset, ps1_mmce_fs_result_t* result);

/* Core 0. SET_DISC_OVERLAY: from now on every read of the disc's sectors
   (READ_SECTORS, bursts, the SECT view) sees the overlay in blob tag; four
   zero bytes: none. Gone when the disc is unmounted. */
ps1_mmce_fs_result_t ps1_mmce_fs_disc_set_overlay(const char tag[4], uint32_t guard);
/* Puts the overlay's data over count bytes just read from position at of the
   sector data. Returns the bytes that may be used: fewer when it meets a
   guarded sector (*result ACCESS) or an I/O error. */
uint32_t ps1_mmce_fs_disc_overlay_apply(uint32_t at, uint8_t* data, uint32_t count, ps1_mmce_fs_result_t* result);
/* The overlay's second address range in the sector data, 0: no overlay. */
uint32_t ps1_mmce_fs_disc_window(void);

/* READ_SECTORS_BURST (doc/ps1-mmce-burst.md): Core 0 keeps the next sectors
   ready to send, cut into pieces that each end in two checksum words. */
#define PS1_MMCE_FS_DISC_BURST_MIN 256U
/* Bursts only: from this sector on, four sectors of an audio track are one of XA-ADPCM. */
#define PS1_MMCE_FS_DISC_SOUND_WINDOW 0x60000U
typedef enum {
    PS1_MMCE_FS_DISC_BURST_LOADING, /* not there yet */
    PS1_MMCE_FS_DISC_BURST_READY,
    PS1_MMCE_FS_DISC_BURST_ERROR,
} ps1_mmce_fs_disc_burst_state_t;

/* Core 1 (time critical), backend stopped or between two bytes. Asks for the
   sectors from lba on; frames of an earlier request that fit are kept. */
void ps1_mmce_fs_disc_burst_request(uint8_t handle, uint32_t lba, uint8_t format, uint16_t piece);
/* Core 1. The sector is being sent next: older ones may be overwritten. It
   stays valid until a later sector is announced, so it can be sent again. */
void ps1_mmce_fs_disc_burst_advance(uint32_t lba);
/* Core 1. Word-aligned wire data of an announced sector; *result on ERROR.
   Pieces *zeros to ..._zeros_end() - 1 have only zero bytes. */
ps1_mmce_fs_disc_burst_state_t ps1_mmce_fs_disc_burst_frame(uint32_t lba, const uint8_t** frame, uint8_t* zeros,
                                                            ps1_mmce_fs_result_t* result);
/* The whole pieces of a sector before its error correction. */
static inline uint8_t ps1_mmce_fs_disc_burst_zeros_end(uint16_t size, uint16_t piece) {
    return (uint8_t)((size < 2072U ? size : 2072U) / piece);
}
/* Core 0, while no operation runs: load one missing sector. False: nothing to do. */
bool ps1_mmce_fs_disc_burst_task(void);

/* Core 1 (time critical). track 0: summary (first, last, lead-out);
   1..99: type (0 audio, 1 mode1, 2 mode2), 0, INDEX 01 LBA. */
ps1_mmce_fs_result_t ps1_mmce_fs_disc_toc(uint8_t track, uint8_t* a, uint8_t* b, uint32_t* lba);

/* Core 1 (time critical). Subchannel Q override entry index of the mounted
   disc (the image header's Q table, sorted by LBA): OK with lba / q[10] /
   flags (bit 0: CRC stored in the source), RANGE past the end.
   *count is the table size in both cases. */
ps1_mmce_fs_result_t ps1_mmce_fs_disc_subq(uint16_t index, uint32_t* lba, uint8_t* q, uint8_t* flags, uint16_t* count);
/* Core 1 (time critical). The override for one sector: OK with q[10] / flags,
   NOT_FOUND when it has none. Reads only the table filled at mount, so it is
   safe while Core 0 runs a staged operation. */
ps1_mmce_fs_result_t ps1_mmce_fs_disc_subq_at(uint32_t lba, uint8_t* q, uint8_t* flags, uint16_t* count);

/* Core 0, blob views (ps1-mmce-image.md section 3.2). */
const char* ps1_mmce_fs_disc_path(void);   /* NULL when nothing is mounted */
void ps1_mmce_fs_disc_sectors(uint64_t* base, uint64_t* size);   /* the SECT range */
/* Looks a tag up in the current directory, read through fd. */
ps1_mmce_fs_result_t ps1_mmce_fs_disc_find_blob(int fd, const char tag[4], uint32_t* offset, uint32_t* size);
/* Records [offset, offset + size) as the blob tag (CRC from the stored
   bytes): writes the inactive directory copy through fd, flushed. */
ps1_mmce_fs_result_t ps1_mmce_fs_disc_commit(int fd, const char tag[4], uint32_t offset, uint32_t size);
uint32_t ps1_mmce_fs_disc_crc32(uint32_t crc, const uint8_t* data, uint32_t length);
