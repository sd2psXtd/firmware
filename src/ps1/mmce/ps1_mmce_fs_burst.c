/* READ_SECTORS_BURST (doc/ps1-mmce-burst.md): Core 0 loads the next sectors as
   frames that Core 1 hands to DMA as they are, and makes the sound window. */
#include "ps1_mmce_fs_disc_internal.h"

#include <string.h>

#include "pico.h"
#include "ps1_mmce_fs_sound.h"

/* Burst ring in scratch: sector x belongs in slot x % BURST_SLOTS. */
#define BURST_SLOTS 3U
#define BURST_PIECES_MAX ((2352U + PS1_MMCE_FS_DISC_BURST_MIN - 1U) / PS1_MMCE_FS_DISC_BURST_MIN)
#define BURST_FRAME_BYTES (2352U + 8U * BURST_PIECES_MAX)
_Static_assert(BURST_SLOTS * BURST_FRAME_BYTES <= IMG_HEADER_BYTES, "burst frames exceed the disc scratch buffer");
_Static_assert(offsetof(disc_workspace_t, bytes) % 4U == 0U, "burst frames must be word aligned");
/* Behind it: the encoder of the sound window. */
#define SOUND_STATE (*(ps1_mmce_fs_sound_t*)(void*)(scratch + BURST_SLOTS * BURST_FRAME_BYTES))
_Static_assert(BURST_SLOTS * BURST_FRAME_BYTES + sizeof(ps1_mmce_fs_sound_t) <= IMG_HEADER_BYTES, "no room for the encoder");
typedef struct {
    volatile uint8_t state; /* BURST_SLOT_*; Core 0 */
    uint8_t result;
    uint8_t zeros; /* from this piece to the last one before burst_zeros_end() all is zero */
    uint32_t lba, config, sequence; /* sequence: of the request that loaded it */
} disc_burst_slot_t;
enum { BURST_SLOT_EMPTY, BURST_SLOT_LOADING, BURST_SLOT_READY, BURST_SLOT_ERROR };
static struct {
    disc_burst_slot_t slot[BURST_SLOTS];
    /* Core 1: first sector still needed, handle << 24 | format << 16 | piece
       (0: no request), and a count that is odd while the two change. */
    volatile uint32_t lba, config, sequence;
    uint32_t sound; /* Core 0: the sector of the sound window that goes on where the encoder is, 0: none */
} burst;

void ps1_disc_burst_init(void) {
    memset(&burst, 0, sizeof(burst));
}

void ps1_disc_burst_drop(void) {
    burst.sound = 0U;
    for (unsigned i = 0U; i < BURST_SLOTS; ++i) {
        __atomic_store_n(&burst.slot[i].state, BURST_SLOT_EMPTY, __ATOMIC_SEQ_CST);
    }
}

void ps1_disc_burst_stop(void) {
    burst.config = 0U;
    ps1_disc_burst_drop();
}

/* The checksums start from what was asked for, so data of another sector,
   format, piece or disc fails like damaged data. */
#define BURST_SEED 0x31425344U /* "DSB1" */
static uint32_t burst_seed(uint32_t config, uint32_t lba, uint32_t piece) {
    return BURST_SEED ^ (lba | piece << 20 | ((config >> 16) & 3U) << 26 | (config >> 24) << 28);
}

/* Sound window: sector n of it is the sound of the disc's sectors 4n to 4n + 3 as an XA-ADPCM sector (header to
   error correction, which is zero). What is not of an audio track is silent. */
static ps1_mmce_fs_result_t sound_load(uint32_t at, uint8_t format, uint8_t* out) {
    const uint32_t lba = (at - PS1_MMCE_FS_DISC_SOUND_WINDOW) * 4U;
    if (lba >= disc.leadout || disc.leadout > PS1_MMCE_FS_DISC_SOUND_WINDOW) {
        return PS1_MMCE_FS_RESULT_RANGE;
    }
    if (format != PS1_MMCE_FS_DISC_FORMAT_RAW_NOSYNC || disc.sector_size != 2352U) {
        return PS1_MMCE_FS_RESULT_INVALID;
    }
    if (burst.sound != at) {
        memset(&SOUND_STATE, 0, sizeof(SOUND_STATE));
    }
    burst.sound = 0U;
    stream.loaded = -1;   /* its buffer is used here; it reads again */
    memset(out, 0, 2340U);
    const uint32_t time = lba + 150U;
    const uint8_t header[3] = {(uint8_t)(time / 4500U), (uint8_t)(time / 75U % 60U), (uint8_t)(time % 75U)};
    for (unsigned i = 0U; i < 3U; ++i) {
        out[i] = (uint8_t)(header[i] / 10U << 4 | header[i] % 10U);
    }
    out[3] = 2U;
    out[6] = out[10] = 0x64U;   /* real time, form 2, audio */
    out[7] = out[11] = 1U;      /* stereo, 37.8 kHz, 4 bits */
    for (unsigned quarter = 0U; quarter < 4U; ++quarter) {
        const uint32_t from = lba + quarter;
        const disc_track_t* track = ps1_disc_track_at(from);
        if (from >= disc.leadout || track == NULL || track->type != 0U) {
            memset(stream.sector_buffer, 0, 2352U);
        } else if (!ps1_disc_read_at(disc.fd, (uint64_t)disc.data_offset + (uint64_t)from * 2352U, stream.sector_buffer, 2352U)) {
            return PS1_MMCE_FS_RESULT_IO_ERROR;
        }
        ps1_mmce_fs_sound_encode(&SOUND_STATE, (const int16_t*)(const void*)stream.sector_buffer, quarter, out + 12);
    }
    burst.sound = at + 1U;
    return PS1_MMCE_FS_RESULT_OK;
}

/* Reads the slice to the end of the frame, then moves it down piece by piece
   behind its predecessor's checksums. */
static ps1_mmce_fs_result_t burst_load(uint8_t* frame, uint32_t config, uint32_t lba, uint8_t* zeros) {
    uint8_t format = (uint8_t)(config >> 16) & 15U;
    uint32_t size = ps1_mmce_fs_disc_format_size(format), piece = config & 0xFFFFU;
    uint16_t start;
    uint8_t* in = frame + BURST_FRAME_BYTES - size;
    ps1_mmce_fs_result_t result = PS1_MMCE_FS_RESULT_BAD_HANDLE;
    if (ps1_disc_mounted() && lba >= PS1_MMCE_FS_DISC_SOUND_WINDOW && lba < OVERLAY_WINDOW) {
        result = sound_load(lba, format, in);
    } else if (ps1_disc_mounted() && (result = ps1_disc_slice(lba, format, &start)) == PS1_MMCE_FS_RESULT_OK) {
        result = ps1_disc_read(lba, start, in, size);
    }
    if (result != PS1_MMCE_FS_RESULT_OK) {
        return result;
    }
    const uint32_t* from = (const uint32_t*)(const void*)in;
    uint32_t* to = (uint32_t*)(void*)frame;
    const uint8_t end = ps1_mmce_fs_disc_burst_zeros_end((uint16_t)size, (uint16_t)piece);
    *zeros = 0U;
    for (uint32_t index = 0U; size; ++index) {
        uint32_t n = size < piece ? size : piece;
        uint32_t a = burst_seed(config, lba, index), b = 0U, any = 0U;
        for (uint32_t words = n / 4U; words; --words) {
            uint32_t word = *from++;
            any |= word;
            a += word;
            b += a;
            *to++ = word;
        }
        if (any != 0U && index < end) {
            *zeros = (uint8_t)(index + 1U);
        }
        *to++ = a;
        *to++ = b;
        size -= n;
    }
    return PS1_MMCE_FS_RESULT_OK;
}

static bool burst_snapshot(uint32_t* lba, uint32_t* config, uint32_t* seen) {
    uint32_t sequence = *seen = __atomic_load_n(&burst.sequence, __ATOMIC_SEQ_CST);
    *lba = __atomic_load_n(&burst.lba, __ATOMIC_SEQ_CST);
    *config = __atomic_load_n(&burst.config, __ATOMIC_SEQ_CST);
    return !(sequence & 1U) && sequence == __atomic_load_n(&burst.sequence, __ATOMIC_SEQ_CST);
}

bool ps1_mmce_fs_disc_burst_task(void) {
    uint32_t lba, config, sequence;
    if (!burst_snapshot(&lba, &config, &sequence) || config == 0U || !ps1_disc_mounted()) {
        return false;
    }
    for (uint32_t ahead = 0U; ahead < BURST_SLOTS; ++ahead) {
        uint32_t wanted = lba + ahead;
        disc_burst_slot_t* slot = &burst.slot[wanted % BURST_SLOTS];
        uint8_t before = slot->state;
        if (slot->lba == wanted && slot->config == config &&
            (before == BURST_SLOT_READY || (before == BURST_SLOT_ERROR && slot->sequence == sequence))) {
            continue;   /* an error is tried again with the next request */
        }
        /* Core 1 publishes a request before it looks at a slot, this side marks
           the slot before it looks at the request again: one of them notices. */
        __atomic_store_n(&slot->state, BURST_SLOT_LOADING, __ATOMIC_SEQ_CST);
        uint32_t now_lba, now_config, now_sequence;
        if (!burst_snapshot(&now_lba, &now_config, &now_sequence) || now_config != config || wanted - now_lba >= BURST_SLOTS) {
            __atomic_store_n(&slot->state, before, __ATOMIC_SEQ_CST);
            return true;
        }
        ps1_mmce_fs_result_t result =
            burst_load(scratch + (wanted % BURST_SLOTS) * BURST_FRAME_BYTES, config, wanted, &slot->zeros);
        /* After the data: Core 1 may still hold the state from before. */
        __atomic_store_n(&slot->result, (uint8_t)result, __ATOMIC_SEQ_CST);
        __atomic_store_n(&slot->sequence, sequence, __ATOMIC_SEQ_CST);
        __atomic_store_n(&slot->config, config, __ATOMIC_SEQ_CST);
        __atomic_store_n(&slot->lba, wanted, __ATOMIC_SEQ_CST);
        __atomic_store_n(&slot->state, result == PS1_MMCE_FS_RESULT_OK ? BURST_SLOT_READY : BURST_SLOT_ERROR, __ATOMIC_SEQ_CST);
        return true;
    }
    return false;
}

void __time_critical_func(ps1_mmce_fs_disc_burst_request)(uint8_t handle, uint32_t lba, uint8_t format, uint16_t piece) {
    uint32_t config = (uint32_t)handle << 24 | (uint32_t)format << 16 | piece;
    uint32_t sequence = burst.sequence;
    __atomic_store_n(&burst.sequence, sequence + 1U, __ATOMIC_SEQ_CST);
    __atomic_store_n(&burst.lba, lba, __ATOMIC_SEQ_CST);
    __atomic_store_n(&burst.config, config, __ATOMIC_SEQ_CST);
    __atomic_store_n(&burst.sequence, sequence + 2U, __ATOMIC_SEQ_CST);
}

void __time_critical_func(ps1_mmce_fs_disc_burst_advance)(uint32_t lba) {
    __atomic_store_n(&burst.lba, lba, __ATOMIC_SEQ_CST);
}

ps1_mmce_fs_disc_burst_state_t __time_critical_func(ps1_mmce_fs_disc_burst_frame)(uint32_t lba, const uint8_t** frame,
                                                                                 uint8_t* zeros,
                                                                                 ps1_mmce_fs_result_t* result) {
    unsigned index = lba % BURST_SLOTS;
    disc_burst_slot_t* slot = &burst.slot[index];
    uint8_t state = __atomic_load_n(&slot->state, __ATOMIC_SEQ_CST);
    if (__atomic_load_n(&slot->lba, __ATOMIC_SEQ_CST) != lba || __atomic_load_n(&slot->config, __ATOMIC_SEQ_CST) != burst.config ||
        (state != BURST_SLOT_READY &&
         (state != BURST_SLOT_ERROR || __atomic_load_n(&slot->sequence, __ATOMIC_SEQ_CST) != burst.sequence))) {
        return PS1_MMCE_FS_DISC_BURST_LOADING;
    }
    *frame = scratch + index * BURST_FRAME_BYTES;
    *zeros = slot->zeros;
    *result = (ps1_mmce_fs_result_t)__atomic_load_n(&slot->result, __ATOMIC_SEQ_CST);
    if (__atomic_load_n(&slot->state, __ATOMIC_SEQ_CST) != state) {
        return PS1_MMCE_FS_DISC_BURST_LOADING;   /* reloaded meanwhile: look again */
    }
    return state == BURST_SLOT_READY ? PS1_MMCE_FS_DISC_BURST_READY : PS1_MMCE_FS_DISC_BURST_ERROR;
}
