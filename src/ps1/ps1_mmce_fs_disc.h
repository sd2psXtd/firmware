#pragma once

/* PS1 MMCE FS disc image extension (ps1-mmce/doc/ps1-mmce-disc.md):
   a CUE-described image mounted for sector-addressed reads. Core 0 owns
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

/* Core 0. Parse the CUE at the physical path and mount it. */
ps1_mmce_fs_result_t ps1_mmce_fs_disc_mount(const char* physical_cue);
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
