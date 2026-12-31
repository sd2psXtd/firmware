/* SET_DISC_OVERLAY (ps1-mmce/doc/ps1-mmce-disc.md): runs of sectors whose user
   data comes from a blob, or that are not readable. */
#include "ps1_mmce_fs_disc_internal.h"

#include <fcntl.h>
#include <string.h>

#include "ps1_mmce_fs_internal.h"
#include "sd.h"

#define OVERLAY_MAGIC       "OVL1"
#define OVERLAY_HEADER      16U
#define overlay_runs        (PS1_FS_WORK.overlay_runs)
static struct {
    int fd;          /* its own: far from the sectors, near the blob */
    uint16_t count;  /* 0: no overlay */
    uint32_t data;   /* file offset of data sector 0 */
    uint32_t guard;  /* groups that are not readable */
} overlay = {.fd = -1};

void ps1_disc_overlay_init(void) {
    memset(&overlay, 0, sizeof(overlay));
    overlay.fd = -1;
}

void ps1_disc_overlay_clear(void) {
    if (overlay.fd >= 0) {
        sd_close(overlay.fd);
    }
    ps1_disc_overlay_init();
}

static ps1_mmce_fs_result_t overlay_load(const char tag[4]) {
    uint32_t offset = 0U, size = 0U;
    uint8_t header[OVERLAY_HEADER];
    ps1_mmce_fs_result_t result = ps1_mmce_fs_disc_find_blob(overlay.fd, tag, &offset, &size);
    if (result != PS1_MMCE_FS_RESULT_OK) {
        return result;
    }
    if (size < sizeof(header) || !ps1_disc_read_at(overlay.fd, offset, header, sizeof(header)) ||
        memcmp(header, OVERLAY_MAGIC, 4)) {
        return PS1_MMCE_FS_RESULT_INVALID;
    }
    uint32_t count = le32(header + 4), data = le32(header + 8), stored = le32(header + 12);
    memset(header + 12, 0, 4);
    if (count > PS1_FS_OVERLAY_RUNS_MAX || data > size || count * sizeof(overlay_run_t) > size - sizeof(header)) {
        return PS1_MMCE_FS_RESULT_INVALID;
    }
    uint32_t bytes = count * sizeof(overlay_run_t), end = 0U;
    if (bytes != 0U && !ps1_disc_read_at(overlay.fd, (uint64_t)offset + sizeof(header), (uint8_t*)overlay_runs, bytes)) {
        return PS1_MMCE_FS_RESULT_IO_ERROR;
    }
    if (ps1_mmce_fs_disc_crc32(ps1_mmce_fs_disc_crc32(0U, header, sizeof(header)), (const uint8_t*)overlay_runs,
                               bytes) != stored) {
        return PS1_MMCE_FS_RESULT_INVALID;
    }
    for (uint32_t i = 0U; i < count; ++i) {
        const overlay_run_t* run = &overlay_runs[i];
        uint32_t first = run->first & 0xFFFFFFU;
        if (run->count == 0U || first < end || first >= disc.leadout || run->count > disc.leadout - first ||
            (run->first >> 24) > 31U ||
            (run->data != PS1_FS_OVERLAY_STORED && ((uint32_t)run->data + run->count) * 2048U > size - data)) {
            return PS1_MMCE_FS_RESULT_INVALID;
        }
        end = first + run->count;
    }
    overlay.data = offset + data;
    overlay.count = (uint16_t)count;
    return PS1_MMCE_FS_RESULT_OK;
}

ps1_mmce_fs_result_t ps1_mmce_fs_disc_set_overlay(const char tag[4], uint32_t guard) {
    static const char none[4] = {0};
    ps1_disc_overlay_clear();
    ps1_disc_burst_drop(); /* sectors read ahead without it */
    if (!ps1_disc_mounted()) {
        return PS1_MMCE_FS_RESULT_BAD_HANDLE;
    }
    if (!memcmp(tag, none, 4)) {
        return PS1_MMCE_FS_RESULT_OK;
    }
    overlay.fd = sd_open(disc.path, O_RDONLY);
    if (overlay.fd < 0) {
        return PS1_MMCE_FS_RESULT_NO_HANDLES;
    }
    overlay.guard = guard;
    ps1_mmce_fs_result_t result = overlay_load(tag);
    if (result != PS1_MMCE_FS_RESULT_OK) {
        ps1_disc_overlay_clear();
    }
    return result;
}

uint32_t ps1_mmce_fs_disc_window(void) {
    return overlay.count ? OVERLAY_WINDOW * disc.sector_size : 0U;
}

static const overlay_run_t* overlay_find(uint32_t lba) {
    unsigned lo = 0U, hi = overlay.count;
    while (lo < hi) {   /* the first run that ends after lba */
        unsigned mid = (lo + hi) / 2U;
        if ((overlay_runs[mid].first & 0xFFFFFFU) + overlay_runs[mid].count <= lba) {
            lo = mid + 1U;
        } else {
            hi = mid;
        }
    }
    return lo < overlay.count && (overlay_runs[lo].first & 0xFFFFFFU) <= lba ? &overlay_runs[lo] : NULL;
}

uint32_t ps1_mmce_fs_disc_overlay_apply(uint32_t at, uint8_t* data, uint32_t count, ps1_mmce_fs_result_t* result) {
    uint32_t done = 0U;
    *result = PS1_MMCE_FS_RESULT_OK;
    while (overlay.count != 0U && done < count) {
        uint32_t lba = (at + done) / disc.sector_size, in = (at + done) % disc.sector_size;
        uint32_t n = disc.sector_size - in < count - done ? disc.sector_size - in : count - done;
        bool window = lba >= OVERLAY_WINDOW;
        lba -= window ? OVERLAY_WINDOW : 0U;
        const overlay_run_t* run = overlay_find(lba);
        if (run != NULL && !window && ((overlay.guard >> (run->first >> 24)) & 1U)) {
            *result = PS1_MMCE_FS_RESULT_ACCESS;
            return done;
        }
        if (run != NULL && run->data != PS1_FS_OVERLAY_STORED) {
            const disc_track_t* track = ps1_disc_track_at(lba);
            uint32_t user = disc.sector_size == 2048U ? 0U : track->type == 1U ? 16U : 24U;
            uint32_t from = in > user ? in : user, to = in + n < user + 2048U ? in + n : user + 2048U;
            uint32_t sector = run->data + (lba - (run->first & 0xFFFFFFU));
            if (from < to && !ps1_disc_read_at(overlay.fd, (uint64_t)overlay.data + sector * 2048U + (from - user),
                                      data + done + (from - in), to - from)) {
                *result = PS1_MMCE_FS_RESULT_IO_ERROR;
                return done;
            }
        }
        done += n;
    }
    return count;
}

uint32_t ps1_disc_overlay_sector(uint32_t lba) {
    return overlay.count != 0U && lba >= OVERLAY_WINDOW ? lba - OVERLAY_WINDOW : lba;
}
