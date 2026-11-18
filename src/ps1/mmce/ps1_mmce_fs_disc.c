#include "ps1_mmce_fs_disc.h"

#include <fcntl.h>
#include <stdio.h>
#include <string.h>

#include "pico.h"
#include "ps1_mmce_fs_cue.h"
#include "sd.h"

#define DISC_FD_CACHE    2U /* descriptors for the two most recently read files */

typedef struct {
    int fd;
    uint8_t file;
    uint32_t stamp;
} disc_fd_t;

static disc_layout_t disc;
static bool mounted;

static disc_fd_t disc_fds[DISC_FD_CACHE];
static uint32_t disc_stamp;

/* Active sector stream (Core 0). */
static struct {
    uint32_t lba, count;
    uint8_t format;
    uint16_t size;
    int32_t loaded;            /* stream-relative sector index in sector_buffer, -1 none */
    uint16_t slice_start;
    uint8_t sector_buffer[2352];
} stream;

uint16_t ps1_mmce_fs_disc_format_size(uint8_t format) {
    switch (format) {
        case PS1_MMCE_FS_DISC_FORMAT_DATA: return 2048U;
        case PS1_MMCE_FS_DISC_FORMAT_RAW_NOSYNC: return 2340U;
        case PS1_MMCE_FS_DISC_FORMAT_RAW: return 2352U;
        case PS1_MMCE_FS_DISC_FORMAT_FORM2: return 2328U;
        default: return 0U;
    }
}

bool ps1_mmce_fs_disc_mounted(void) {
    return mounted;
}

static void disc_close_fds(void) {
    for (unsigned i = 0U; i < DISC_FD_CACHE; ++i) {
        if (disc_fds[i].fd >= 0) {
            sd_close(disc_fds[i].fd);
        }
        disc_fds[i].fd = -1;
        disc_fds[i].stamp = 0U;
    }
}

void ps1_mmce_fs_disc_unmount(void) {
    disc_close_fds();
    mounted = false;
    memset(&disc, 0, sizeof(disc));
    stream.loaded = -1;
}

ps1_mmce_fs_result_t ps1_mmce_fs_disc_mount(const char* physical_cue) {
    if (mounted) {
        return PS1_MMCE_FS_RESULT_NO_HANDLES;
    }
    ps1_mmce_fs_disc_unmount();
    ps1_mmce_fs_result_t result = ps1_mmce_fs_cue_load(&disc, physical_cue);
    if (result == PS1_MMCE_FS_RESULT_OK) {
        mounted = true;
    } else {
        memset(&disc, 0, sizeof(disc));
    }
    return result;
}

/* ---- sector production ---- */

static int disc_fd(uint8_t file) {
    unsigned victim = 0U;
    for (unsigned i = 0U; i < DISC_FD_CACHE; ++i) {
        if (disc_fds[i].fd >= 0 && disc_fds[i].file == file) {
            disc_fds[i].stamp = ++disc_stamp;
            return disc_fds[i].fd;
        }
        if (disc_fds[i].fd < 0 || disc_fds[i].stamp < disc_fds[victim].stamp) {
            victim = i;
        }
    }
    char path[DISC_PATH_MAX];
    if (!ps1_mmce_fs_cue_bin_path(&disc, file, path)) {
        return -1;
    }
    if (disc_fds[victim].fd >= 0) {
        sd_close(disc_fds[victim].fd);
    }
    disc_fds[victim].fd = sd_open(path, O_RDONLY);
    disc_fds[victim].file = file;
    disc_fds[victim].stamp = ++disc_stamp;
    return disc_fds[victim].fd;
}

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
    const disc_file_t* file = &disc.files[track->file];
    uint16_t start = 0U;
    if (file->sector_size == 2048U) {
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
    if (lba >= track->index1 - track->synthetic && lba < track->index1) {
        memset(stream.sector_buffer, 0, sizeof(stream.sector_buffer)); /* PREGAP: not in any file */
        return PS1_MMCE_FS_RESULT_OK;
    }
    uint32_t frame = lba >= track->index1 ? track->index1_frame + (lba - track->index1)
                                          : track->index1_frame - (track->index1 - track->synthetic - lba);
    if (frame >= file->sectors) {
        return PS1_MMCE_FS_RESULT_RANGE;
    }
    int fd = disc_fd(track->file);
    if (fd < 0 || sd_seek64(fd, (int64_t)frame * file->sector_size, SEEK_SET) != 0 ||
        sd_read(fd, stream.sector_buffer, file->sector_size) != (int)file->sector_size) {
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
    for (unsigned i = 0U; i < DISC_FD_CACHE; ++i) {
        disc_fds[i].fd = -1;
    }
    mounted = false;
    memset(&disc, 0, sizeof(disc));
    stream.loaded = -1;
}
