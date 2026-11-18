#pragma once

#include "ps1_mmce_fs_disc.h"

#define DISC_MAX_TRACKS 99U
#define DISC_MAX_FILES  99U
#define DISC_NAME_POOL  3072U
#define DISC_PATH_MAX   256U

typedef struct {
    uint32_t sectors;
    uint16_t sector_size;
    uint16_t name;      /* offset into name pool */
} disc_file_t;

typedef struct {
    uint32_t index0;    /* frames within the file */
    uint32_t index1;
    uint32_t pregap;
    bool has_index0;
    bool has_index1;
} cue_track_positions_t;

typedef struct {
    /* Reuse the parsed CUE positions for the resolved disc layout. */
    union {
        cue_track_positions_t cue;
        struct {
            uint32_t first;        /* first LBA belonging to the track */
            uint32_t index1;       /* INDEX 01 LBA */
            uint32_t index1_frame; /* INDEX 01 position within the file */
            uint32_t synthetic;    /* PREGAP sectors immediately before index1 */
        };
    };
    uint8_t type;       /* 0 audio, 1 mode1, 2 mode2 */
    uint8_t file;
} disc_track_t;

typedef struct {
    uint32_t leadout;
    uint8_t track_count;
    uint8_t file_count;
    char directory[DISC_PATH_MAX];
    disc_file_t files[DISC_MAX_FILES];
    disc_track_t tracks[DISC_MAX_TRACKS];
    char names[DISC_NAME_POOL];
} disc_layout_t;

/* Loads a CUE into a zero-initialized layout. */
ps1_mmce_fs_result_t ps1_mmce_fs_cue_load(disc_layout_t* disc, const char* physical_cue);
bool ps1_mmce_fs_cue_bin_path(const disc_layout_t* disc, unsigned file, char path[DISC_PATH_MAX]);
