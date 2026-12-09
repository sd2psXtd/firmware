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
bool ps1_mmce_fs_disc_mounted(void);

/* Core 0. Prepare a sector stream (lba, count sectors, format) and fill one
   ring block. Returns the number of bytes copied into block (<= capacity);
   *result becomes non-OK when the stream must stop early. */
ps1_mmce_fs_result_t ps1_mmce_fs_disc_begin(uint32_t lba, uint32_t count, uint8_t format);
uint16_t ps1_mmce_fs_disc_fill(uint8_t* block, uint16_t capacity, uint32_t stream_offset, ps1_mmce_fs_result_t* result);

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
