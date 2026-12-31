#pragma once

/* An audio track as XA-ADPCM (doc/ps1-mmce-burst.md, "Sound of audio tracks"): the console's
 * CD controller plays that from its memory, but not the samples of the track. Four
 * sectors of the track (2352 samples at 44.1 kHz) are exactly one of XA-ADPCM (2016 at 37.8 kHz,
 * stereo, 4 bits). No device access here, and no state but the caller's. */
#include <stdint.h>

#define PS1_MMCE_FS_SOUND_TAPS  24U
#define PS1_MMCE_FS_SOUND_BYTES 2304U /* 18 sound groups */

typedef struct {
    int16_t input[2U * (PS1_MMCE_FS_SOUND_TAPS - 1U)]; /* the end of the sector before */
    int16_t output[2][2]; /* what the decoder has put out last, per channel */
    uint8_t running;      /* 0: the decoder's state is not known; the first block must not refer to it */
} ps1_mmce_fs_sound_t;    /* start: all zero */

/* Sector `quarter` (0 to 3, in this order) of the four: 588 samples left/right, little endian. */
void ps1_mmce_fs_sound_encode(ps1_mmce_fs_sound_t* state, const int16_t* sector, unsigned quarter, uint8_t* groups);
