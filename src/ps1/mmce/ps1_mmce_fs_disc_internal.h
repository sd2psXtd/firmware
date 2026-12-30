#pragma once

/* Shared by the parts of the mounted disc, all on Core 0:
 *   ps1_mmce_fs_disc.c    the image: header, blob directory, sectors, READ_SECTORS
 *   ps1_mmce_fs_overlay.c SET_DISC_OVERLAY: sectors that come from a blob
 *   ps1_mmce_fs_burst.c   READ_SECTORS_BURST: sectors ready to send, the sound window */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "bigmem.h"
#include "ps1_mmce_fs_disc.h"

#define IMG_HEADER_BYTES 0x2000U
#define DISC_MAX_TRACKS  99U
#define DISC_SUBQ_MAX    256U

typedef struct {
    uint32_t first;  /* INDEX 00 LBA: first LBA belonging to the track */
    uint32_t index1; /* INDEX 01 LBA */
    uint8_t type;    /* 0 audio, 1 mode1, 2 mode2 */
} disc_track_t;

typedef struct {
    uint32_t lba;
    uint8_t q[10];
    uint8_t flags;
} disc_subq_t;

typedef struct {
    int fd; /* the image, read only (views open their own descriptors) */
    uint32_t data_offset, sector_size, leadout;
    uint8_t track_count;
    disc_track_t tracks[DISC_MAX_TRACKS];
    char path[PS1_MMCE_FS_DISC_PATH_MAX];
} disc_info_t;

/* Active sector stream (READ_SECTORS). */
typedef struct {
    uint32_t lba, count;
    uint8_t format;
    uint16_t size;
    int32_t loaded; /* stream-relative sector index in sector_buffer, -1 none */
    uint16_t slice_start;
    _Alignas(2) uint8_t sector_buffer[2352];
} disc_stream_t;

typedef struct __attribute__((may_alias)) {
    disc_info_t info;
    disc_subq_t overrides[DISC_SUBQ_MAX];
    disc_stream_t active;
    uint8_t bytes[IMG_HEADER_BYTES]; /* header and directory while they are looked at, else the burst ring */
} disc_workspace_t;

#if WITH_PSRAM
/* PS1 DMA uses only the first page. The remaining PS2 page cache is
 * idle until PS1 teardown has closed the mounted image and its views. */
#include "ps1/card_emu/ps1_mc_data_interface.h"
#define DISC_WORK (*(disc_workspace_t*)(void*)(cache + PS1_PAGE_SIZE))
_Static_assert(PS1_PAGE_SIZE + sizeof(disc_workspace_t) <= BIGMEM_CACHE_MIN_BYTES, "disc cache overflow");
#else
extern disc_workspace_t ps1_disc_workspace;
#define DISC_WORK ps1_disc_workspace
#endif
#define disc    (DISC_WORK.info)
#define subq    (DISC_WORK.overrides)
#define stream  (DISC_WORK.active)
#define scratch (DISC_WORK.bytes)

/* ---- ps1_mmce_fs_disc.c ---- */
bool ps1_disc_mounted(void);
bool ps1_disc_read_at(int fd, uint64_t at, uint8_t* out, uint32_t length);
const disc_track_t* ps1_disc_track_at(uint32_t lba);
/* Where the slice of a format starts within a stored sector; RANGE behind the last one. */
ps1_mmce_fs_result_t ps1_disc_slice(uint32_t lba, uint8_t format, uint16_t* start);
/* Reads part of a sector, overlay included. */
ps1_mmce_fs_result_t ps1_disc_read(uint32_t lba, uint32_t start, uint8_t* out, uint32_t size);
static inline uint32_t le32(const uint8_t* b) {
    return (uint32_t)b[0] | (uint32_t)b[1] << 8 | (uint32_t)b[2] << 16 | (uint32_t)b[3] << 24;
}

/* ---- ps1_mmce_fs_overlay.c ---- */
#define OVERLAY_WINDOW 0x80000U /* sector x + this: x, guarded or not */
void ps1_disc_overlay_init(void);
void ps1_disc_overlay_clear(void);
/* The image sector a request means. */
uint32_t ps1_disc_overlay_sector(uint32_t lba);

/* ---- ps1_mmce_fs_burst.c ---- */
void ps1_disc_burst_init(void);
/* The scratch buffer is about to be used for something else. */
void ps1_disc_burst_drop(void);
/* The disc is gone: nothing is loaded before the next request. */
void ps1_disc_burst_stop(void);
