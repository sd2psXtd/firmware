#include "ps1_mmce_fs_disc.h"

#include <fcntl.h>
#include <stdio.h>
#include <string.h>

#include "pico.h"
#include "sd.h"
#include "bigmem.h"

/* Single-file disc image (ps1-mmce/doc/ps1-mmce-image.md): LBA x at
   data_offset + x * sector_size, TOC and subchannel Q table in the header,
   tagged blobs behind an A/B directory. CUE/BIN is not mounted. */

#define IMG_HEADER_BYTES 0x2000U
#define IMG_TRACKS_AT    0x200U
#define IMG_SUBQ_AT      0xA00U
#define IMG_DIR_A        0x2000U
#define IMG_DIR_B        0x3000U
#define IMG_DIR_BYTES    0x1000U
#define IMG_ALIGN        4096U
#define IMG_MAX_BLOBS    255U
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

/* Active sector stream (Core 0). */
typedef struct {
    uint32_t lba, count;
    uint8_t format;
    uint16_t size;
    int32_t loaded; /* stream-relative sector index in sector_buffer, -1 none */
    uint16_t slice_start;
    uint8_t sector_buffer[2352];
} disc_stream_t;

typedef struct __attribute__((may_alias)) {
    disc_info_t info;
    disc_subq_t overrides[DISC_SUBQ_MAX];
    disc_stream_t active;
    uint8_t bytes[IMG_HEADER_BYTES];
} disc_workspace_t;

#if WITH_PSRAM
/* PS1 DMA uses only the first page. The remaining PS2 page cache is
 * idle until PS1 teardown has closed the mounted image and its views. */
#include "ps1/card_emu/ps1_mc_data_interface.h"
#define DISC_WORK (*(disc_workspace_t *)(void *)(cache + PS1_PAGE_SIZE))
_Static_assert(PS1_PAGE_SIZE + sizeof(disc_workspace_t) <= BIGMEM_CACHE_MIN_BYTES, "disc cache overflow");
#else
static disc_workspace_t DISC_WORK;
#endif
#define disc (DISC_WORK.info)
#define subq (DISC_WORK.overrides)
#define stream (DISC_WORK.active)
#define scratch (DISC_WORK.bytes)
static bool mounted;
static uint16_t subq_count;

uint16_t ps1_mmce_fs_disc_format_size(uint8_t format) {
    switch (format) {
        case PS1_MMCE_FS_DISC_FORMAT_DATA: return 2048U;
        case PS1_MMCE_FS_DISC_FORMAT_RAW_NOSYNC: return 2340U;
        case PS1_MMCE_FS_DISC_FORMAT_RAW: return 2352U;
        case PS1_MMCE_FS_DISC_FORMAT_FORM2: return 2328U;
        default: return 0U;
    }
}

void ps1_mmce_fs_disc_unmount(void) {
    if (disc.fd >= 0) {
        sd_close(disc.fd);
    }
    memset(&disc, 0, sizeof(disc));
    disc.fd = -1;
    mounted = false;
    subq_count = 0U;
    stream.loaded = -1;
}

static uint32_t le32(const uint8_t* b) {
    return (uint32_t)b[0] | (uint32_t)b[1] << 8 | (uint32_t)b[2] << 16 | (uint32_t)b[3] << 24;
}

static void put32(uint8_t* b, uint32_t v) {
    b[0] = (uint8_t)v;
    b[1] = (uint8_t)(v >> 8);
    b[2] = (uint8_t)(v >> 16);
    b[3] = (uint8_t)(v >> 24);
}

/* CRC-32 (IEEE, as zlib), nibble table. */
uint32_t ps1_mmce_fs_disc_crc32(uint32_t crc, const uint8_t* data, uint32_t length) {
    static const uint32_t nibble[16] = {
        0x00000000U, 0x1DB71064U, 0x3B6E20C8U, 0x26D930ACU, 0x76DC4190U, 0x6B6B51F4U, 0x4DB26158U, 0x5005713CU,
        0xEDB88320U, 0xF00F9344U, 0xD6D6A3E8U, 0xCB61B38CU, 0x9B64C2B0U, 0x86D3D2D4U, 0xA00AE278U, 0xBDBDF21CU,
    };
    crc = ~crc;
    for (uint32_t i = 0U; i < length; ++i) {
        crc ^= data[i];
        crc = (crc >> 4) ^ nibble[crc & 15U];
        crc = (crc >> 4) ^ nibble[crc & 15U];
    }
    return ~crc;
}

static bool read_at(int fd, uint64_t at, uint8_t* out, uint32_t length) {
    return sd_seek64(fd, (int64_t)at, SEEK_SET) == 0 && sd_read(fd, out, length) == (int)length;
}

static ps1_mmce_fs_result_t parse_header(uint64_t file_size) {
    uint32_t stored = le32(scratch + 508);
    memset(scratch + 508, 0, 4);
    if (ps1_mmce_fs_disc_crc32(0U, scratch, IMG_HEADER_BYTES) != stored) {
        return PS1_MMCE_FS_RESULT_INVALID;
    }
    uint16_t version = (uint16_t)(scratch[8] | scratch[9] << 8), required = (uint16_t)(scratch[10] | scratch[11] << 8);
    uint32_t offset = le32(scratch + 12), size = le32(scratch + 16), count = le32(scratch + 20);
    unsigned first = scratch[24], last = scratch[25], nsubq = (unsigned)(scratch[26] | scratch[27] << 8);
    if (version != 1U || required != 0U) {
        return PS1_MMCE_FS_RESULT_UNSUPPORTED;
    }
    if ((size != 2048U && size != 2352U) || count == 0U || offset % IMG_ALIGN || offset < IMG_DIR_B + IMG_DIR_BYTES ||
        first != 1U || last < first || last > DISC_MAX_TRACKS || nsubq > DISC_SUBQ_MAX ||
        (size == 2048U && last != 1U) || file_size < (uint64_t)offset + (uint64_t)count * size) {
        return PS1_MMCE_FS_RESULT_INVALID;
    }
    for (unsigned n = first; n <= last; ++n) {
        const uint8_t* e = scratch + IMG_TRACKS_AT + 16U * (n - 1U);
        disc_track_t* t = &disc.tracks[n - 1U];
        t->type = e[1];
        t->first = le32(e + 4);
        t->index1 = le32(e + 8);
        if (e[0] != n || t->type > 2U || t->first > t->index1 || t->index1 >= count ||
            (n > 1U && t->first < disc.tracks[n - 2U].index1) || (n == 1U && t->first != 0U) ||
            (size == 2048U && t->type != 1U)) {
            return PS1_MMCE_FS_RESULT_INVALID;
        }
    }
    for (unsigned k = 0U; k < nsubq; ++k) {
        const uint8_t* e = scratch + IMG_SUBQ_AT + 16U * k;
        subq[k].lba = le32(e);
        memcpy(subq[k].q, e + 4, 10U);
        subq[k].flags = e[14];
        if (k && subq[k].lba <= subq[k - 1U].lba) {   /* GET_SUBQ_AT searches it */
            return PS1_MMCE_FS_RESULT_INVALID;
        }
    }
    disc.data_offset = offset;
    disc.sector_size = size;
    disc.leadout = count;
    disc.track_count = (uint8_t)last;
    subq_count = (uint16_t)nsubq;
    return PS1_MMCE_FS_RESULT_OK;
}

/* The valid directory copy with the higher generation, read through fd into
   scratch[0..4095]. Returns its offset, 0 if neither copy is valid. */
static uint32_t read_directory(int fd, uint32_t* generation) {
    uint32_t best = 0U, best_gen = 0U;
    for (unsigned c = 0U; c < 2U; ++c) {
        uint32_t at = c ? IMG_DIR_B : IMG_DIR_A;
        if (!read_at(fd, at, scratch, IMG_DIR_BYTES)) {
            continue;
        }
        uint32_t gen = le32(scratch), n = le32(scratch + 4), stored = le32(scratch + 8);
        if (n > IMG_MAX_BLOBS) {
            continue;
        }
        memset(scratch + 8, 0, 4);
        if (ps1_mmce_fs_disc_crc32(0U, scratch, 16U + 16U * n) == stored && (!best || gen > best_gen)) {
            best = at;
            best_gen = gen;
        }
    }
    if (best && !read_at(fd, best, scratch, IMG_DIR_BYTES)) {
        best = 0U;
    }
    *generation = best_gen;
    return best;
}

ps1_mmce_fs_result_t ps1_mmce_fs_disc_mount(const char* physical) {
    if (mounted) {
        return PS1_MMCE_FS_RESULT_NO_HANDLES;
    }
    ps1_mmce_fs_disc_unmount();
    if (strlen(physical) >= sizeof(disc.path)) {
        return PS1_MMCE_FS_RESULT_NAME_TOO_LONG;
    }
    disc.fd = sd_open(physical, O_RDONLY);
    if (disc.fd < 0) {
        return sd_exists(physical) ? PS1_MMCE_FS_RESULT_IO_ERROR : PS1_MMCE_FS_RESULT_NOT_FOUND;
    }
    ps1_mmce_fs_result_t result = PS1_MMCE_FS_RESULT_OK;
    uint32_t generation = 0U;
    if (!read_at(disc.fd, 0U, scratch, 8U) || memcmp(scratch, "MMCEDISC", 8)) {
        result = PS1_MMCE_FS_RESULT_UNSUPPORTED; /* CUE/BIN and other formats */
    } else if (!read_at(disc.fd, 0U, scratch, IMG_HEADER_BYTES)) {
        result = PS1_MMCE_FS_RESULT_INVALID;
    } else {
        result = parse_header(sd_filesize64(disc.fd));
    }
    if (result == PS1_MMCE_FS_RESULT_OK && !read_directory(disc.fd, &generation)) {
        result = PS1_MMCE_FS_RESULT_INVALID;
    }
    if (result == PS1_MMCE_FS_RESULT_OK) {
        snprintf(disc.path, sizeof(disc.path), "%s", physical);
        mounted = true;
    } else {
        ps1_mmce_fs_disc_unmount();
    }
    return result;
}

const char* ps1_mmce_fs_disc_path(void) {
    return mounted ? disc.path : NULL;
}

void ps1_mmce_fs_disc_sectors(uint64_t* base, uint64_t* size) {
    *base = disc.data_offset;
    *size = (uint64_t)disc.leadout * disc.sector_size;
}

ps1_mmce_fs_result_t ps1_mmce_fs_disc_find_blob(int fd, const char tag[4], uint32_t* offset, uint32_t* size) {
    uint32_t generation = 0U;
    if (!mounted || !read_directory(fd, &generation)) {
        return PS1_MMCE_FS_RESULT_IO_ERROR;
    }
    uint32_t n = le32(scratch + 4);
    for (uint32_t k = 0U; k < n; ++k) {
        const uint8_t* e = scratch + 16U + 16U * k;
        if (!memcmp(e, tag, 4)) {
            *offset = le32(e + 4);
            *size = le32(e + 8);
            return PS1_MMCE_FS_RESULT_OK;
        }
    }
    return PS1_MMCE_FS_RESULT_NOT_FOUND;
}

/* Directory steps 2-4 (flush, inactive copy with generation + 1, flush),
   through the writer's descriptor. The blob's CRC is computed from the
   stored bytes. */
ps1_mmce_fs_result_t ps1_mmce_fs_disc_commit(int fd, const char tag[4], uint32_t offset, uint32_t size) {
    uint32_t crc = 0U;
    for (uint32_t done = 0U; done < size;) {
        uint32_t n = size - done < IMG_DIR_BYTES ? size - done : IMG_DIR_BYTES;
        if (!read_at(fd, (uint64_t)offset + done, scratch, n)) {
            return PS1_MMCE_FS_RESULT_IO_ERROR;
        }
        crc = ps1_mmce_fs_disc_crc32(crc, scratch, n);
        done += n;
    }
    uint32_t generation = 0U;
    uint32_t active = read_directory(fd, &generation);
    if (!active) {
        return PS1_MMCE_FS_RESULT_IO_ERROR;
    }
    uint32_t n = le32(scratch + 4), k = 0U;
    while (k < n && memcmp(scratch + 16U + 16U * k, tag, 4)) {
        ++k;
    }
    if (k == n) {
        if (n == IMG_MAX_BLOBS) {
            return PS1_MMCE_FS_RESULT_NO_SPACE;
        }
        ++n;
    }
    uint8_t* e = scratch + 16U + 16U * k;
    memcpy(e, tag, 4);
    put32(e + 4, offset);
    put32(e + 8, size);
    put32(e + 12, crc);
    put32(scratch, generation + 1U);
    put32(scratch + 4, n);
    memset(scratch + 8, 0, 4);
    put32(scratch + 8, ps1_mmce_fs_disc_crc32(0U, scratch, 16U + 16U * n));
    uint32_t bytes = 16U + 16U * n, written = 0U;
    sd_flush(fd);
    if (sd_seek64(fd, active == IMG_DIR_A ? IMG_DIR_B : IMG_DIR_A, SEEK_SET) != 0 ||
        sd_write_once(fd, scratch, bytes, &written) != 0 || written != bytes) {
        return PS1_MMCE_FS_RESULT_IO_ERROR;
    }
    sd_flush(fd);
    return PS1_MMCE_FS_RESULT_OK;
}

ps1_mmce_fs_result_t __time_critical_func(ps1_mmce_fs_disc_subq)(uint16_t index, uint32_t* lba, uint8_t* q,
                                                                  uint8_t* flags, uint16_t* count) {
    *count = mounted ? subq_count : 0U;
    if (!mounted) {
        return PS1_MMCE_FS_RESULT_BAD_HANDLE;
    }
    if (index >= subq_count) {
        return PS1_MMCE_FS_RESULT_RANGE;
    }
    *lba = subq[index].lba;
    memcpy(q, subq[index].q, 10U);
    *flags = subq[index].flags;
    return PS1_MMCE_FS_RESULT_OK;
}

ps1_mmce_fs_result_t __time_critical_func(ps1_mmce_fs_disc_subq_at)(uint32_t lba, uint8_t* q, uint8_t* flags,
                                                                     uint16_t* count) {
    unsigned lo = 0U, hi;
    *count = mounted ? subq_count : 0U;
    if (!mounted) {
        return PS1_MMCE_FS_RESULT_BAD_HANDLE;
    }
    for (hi = subq_count; lo < hi;) {
        unsigned mid = (lo + hi) / 2U;
        if (subq[mid].lba < lba) {
            lo = mid + 1U;
        } else {
            hi = mid;
        }
    }
    if (lo == subq_count || subq[lo].lba != lba) {
        return PS1_MMCE_FS_RESULT_NOT_FOUND;
    }
    memcpy(q, subq[lo].q, 10U);
    *flags = subq[lo].flags;
    return PS1_MMCE_FS_RESULT_OK;
}

/* ---- sector production ---- */

static const disc_track_t* disc_track_at(uint32_t lba) {
    const disc_track_t* found = NULL;
    for (unsigned t = 0U; t < disc.track_count; ++t) {
        if (disc.tracks[t].first <= lba) {
            found = &disc.tracks[t];
        }
    }
    return found;
}

/* Loads one sector and selects the requested slice. */
static ps1_mmce_fs_result_t disc_load(uint32_t lba) {
    const disc_track_t* track = disc_track_at(lba);
    if (lba >= disc.leadout || track == NULL) {
        return PS1_MMCE_FS_RESULT_RANGE;
    }
    uint16_t start = 0U;
    if (disc.sector_size == 2048U) {
        if (stream.format != PS1_MMCE_FS_DISC_FORMAT_DATA) {
            return PS1_MMCE_FS_RESULT_UNSUPPORTED;
        }
    } else if (track->type == 0U) {
        if (stream.format != PS1_MMCE_FS_DISC_FORMAT_RAW) {
            return PS1_MMCE_FS_RESULT_INVALID;
        }
    } else {
        switch (stream.format) {
            case PS1_MMCE_FS_DISC_FORMAT_DATA: start = track->type == 1U ? 16U : 24U; break;
            case PS1_MMCE_FS_DISC_FORMAT_RAW_NOSYNC: start = 12U; break;
            case PS1_MMCE_FS_DISC_FORMAT_FORM2: start = 24U; break;
            default: start = 0U; break;
        }
    }
    stream.slice_start = start;
    if (!read_at(disc.fd, (uint64_t)disc.data_offset + (uint64_t)lba * disc.sector_size, stream.sector_buffer,
                 disc.sector_size)) {
        return PS1_MMCE_FS_RESULT_IO_ERROR;
    }
    return PS1_MMCE_FS_RESULT_OK;
}

ps1_mmce_fs_result_t ps1_mmce_fs_disc_begin(uint32_t lba, uint32_t count, uint8_t format) {
    stream.size = ps1_mmce_fs_disc_format_size(format);
    stream.lba = lba;
    stream.count = count;
    stream.format = format;
    stream.loaded = -1;
    if (!mounted) {
        return PS1_MMCE_FS_RESULT_BAD_HANDLE;
    }
    if (!stream.size || !count) {
        return PS1_MMCE_FS_RESULT_INVALID;
    }
    if (lba >= disc.leadout) {
        return PS1_MMCE_FS_RESULT_RANGE;
    }
    return PS1_MMCE_FS_RESULT_OK;
}

uint16_t ps1_mmce_fs_disc_fill(uint8_t* block, uint16_t capacity, uint32_t stream_offset, ps1_mmce_fs_result_t* result) {
    uint16_t filled = 0U;
    uint32_t total = stream.count * stream.size;
    *result = PS1_MMCE_FS_RESULT_OK;
    while (filled < capacity && stream_offset < total) {
        int32_t sector = (int32_t)(stream_offset / stream.size);
        uint16_t within = (uint16_t)(stream_offset % stream.size);
        if (sector != stream.loaded) {
            *result = disc_load(stream.lba + (uint32_t)sector);
            if (*result != PS1_MMCE_FS_RESULT_OK) {
                stream.loaded = -1;
                break;
            }
            stream.loaded = sector;
        }
        uint32_t n = (uint32_t)stream.size - within;
        if (n > (uint32_t)(capacity - filled)) {
            n = (uint32_t)(capacity - filled);
        }
        memcpy(block + filled, stream.sector_buffer + stream.slice_start + within, n);
        filled = (uint16_t)(filled + n);
        stream_offset += n;
    }
    return filled;
}

/* ---- TOC (Core 1) ---- */

ps1_mmce_fs_result_t __time_critical_func(ps1_mmce_fs_disc_toc)(uint8_t track, uint8_t* a, uint8_t* b, uint32_t* lba) {
    *a = 0U;
    *b = 0U;
    *lba = 0U;
    if (!mounted) {
        return PS1_MMCE_FS_RESULT_BAD_HANDLE;
    }
    if (track == 0U) {
        *a = 1U;
        *b = disc.track_count;
        *lba = disc.leadout;
        return PS1_MMCE_FS_RESULT_OK;
    }
    if (track > disc.track_count) {
        return PS1_MMCE_FS_RESULT_RANGE;
    }
    *a = disc.tracks[track - 1U].type;
    *lba = disc.tracks[track - 1U].index1;
    return PS1_MMCE_FS_RESULT_OK;
}

void ps1_mmce_fs_disc_init(void) {
    memset(&disc, 0, sizeof(disc));
    disc.fd = -1;
    mounted = false;
    subq_count = 0U;
    stream.loaded = -1;
}
