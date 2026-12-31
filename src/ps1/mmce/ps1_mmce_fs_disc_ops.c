/* Operations on the mounted disc: mounting an image or a playlist, changing
   discs, the overlay, READ_SECTORS. */
#include "ps1_mmce_fs_internal.h"

#include <string.h>

#include "ps1_mmce_fs_disc.h"
#include "ps1_mmce_fs_playlist.h"

static bool fs_disc_stream_started;
static uint8_t fs_disc_number; /* the mounted image's number in its playlist, 1 without one */
#define fs_disc_overlay (PS1_FS_WORK.disc_overlays)

void ps1_fs_end_sector_stream(void) {
    fs_disc_stream_started = false;
}

/* Mounts image number of the playlist at path; an image is a list of one. */
static ps1_mmce_fs_result_t fs_mount_number(const char* path, unsigned number) {
    char physical[PS1_FS_PATH_MAX];
    ps1_mmce_fs_result_t result = number <= (ps1_mmce_fs_is_playlist(path) ? PS1_FS_DISCS_MAX : 1U)
                                      ? PS1_MMCE_FS_RESULT_OK : PS1_MMCE_FS_RESULT_RANGE;
    if (result == PS1_MMCE_FS_RESULT_OK && ps1_mmce_fs_is_playlist(path)) {
        result = ps1_mmce_fs_playlist_entry(path, number, physical, sizeof(physical));
        path = physical;
    }
    if (result == PS1_MMCE_FS_RESULT_OK) {
        ps1_mmce_fs_disc_unmount();
        result = ps1_mmce_fs_disc_mount(path);
        fs_disc_number = (uint8_t)number;
    }
    return result;
}

void ps1_fs_open_disc(void) {
    char physical[PS1_FS_PATH_MAX];
    ps1_mmce_fs_result_t result = PS1_MMCE_FS_RESULT_OK;
    fs_op_data.handle = 0xFFU;
    if (!ps1_fs_root_ready()) {
        result = PS1_MMCE_FS_RESULT_IO_ERROR;
    } else if (!ps1_fs_build_path((const char*)fs_op_data.path[0], physical, sizeof(physical))) {
        result = PS1_MMCE_FS_RESULT_NAME_TOO_LONG;
    }
    if (result == PS1_MMCE_FS_RESULT_OK) {
        ps1_fs_close_undelivered_handles();
    }
    int slot = ps1_fs_find_free_handle_slot();
    if (result == PS1_MMCE_FS_RESULT_OK && slot < 0) {
        result = PS1_MMCE_FS_RESULT_NO_HANDLES;
    }
    if (result == PS1_MMCE_FS_RESULT_OK && ps1_mmce_fs_disc_path() != NULL) {
        result = PS1_MMCE_FS_RESULT_NO_HANDLES; /* one disc at a time */
    }
    if (result == PS1_MMCE_FS_RESULT_OK) {
        memset(fs_disc_overlay, 0, sizeof(fs_disc_overlay));
        result = fs_mount_number(physical, 1U);
        if (result == PS1_MMCE_FS_RESULT_RANGE) {
            result = PS1_MMCE_FS_RESULT_INVALID; /* a playlist without images */
        }
    }
    if (result == PS1_MMCE_FS_RESULT_OK) {
        ps1_fs_publish_handle(slot, -1, FS_HANDLE_DISC, physical, 0U);
        result = ps1_fs_cancel_undelivered_open(slot);
    }
    fs_op_data.result = result;
}

/* CHANGE_DISC: the image's overlay and the views (their files are closed)
   for image number; on an error nothing is mounted. */
static ps1_mmce_fs_result_t fs_change_to(const char* path, unsigned number) {
    static const char none[4] = {0};
    ps1_mmce_fs_result_t result = fs_mount_number(path, number);
    if (result == PS1_MMCE_FS_RESULT_OK) {
        const disc_overlay_t* set = &fs_disc_overlay[number - 1U]; /* a mounted number is in range */
        if (memcmp(set->tag, none, 4) != 0) {
            result = ps1_mmce_fs_disc_set_overlay(set->tag, set->guard);
        }
    }
    if (result == PS1_MMCE_FS_RESULT_OK) {
        result = ps1_fs_reopen_views();
    }
    return result;
}

/* CHANGE_DISC: handle = disc handle, flags = image number, 0: the next one,
   after the last one the first. If that fails, the old one is mounted again. */
void ps1_fs_change_disc(void) {
    const fs_handle_t* disc = ps1_fs_find_delivered_handle(fs_op_data.handle, FS_HANDLE_DISC);
    const unsigned was = fs_disc_number;
    unsigned number = fs_op_data.flags != 0U ? fs_op_data.flags : was + 1U;
    ps1_fs_ra_drop();
    fs_disc_stream_started = false;
    ps1_fs_close_undelivered_handles();
    fs_op_data.result = PS1_MMCE_FS_RESULT_BAD_HANDLE;
    if (disc == NULL) {
        return;
    }
    if (ps1_fs_writing_view_open()) {
        fs_op_data.result = PS1_MMCE_FS_RESULT_ACCESS; /* an uncommitted blob */
        return;
    }
    ps1_fs_close_view_files();
    ps1_mmce_fs_result_t result = fs_change_to(disc->path, number);
    if (result == PS1_MMCE_FS_RESULT_RANGE && fs_op_data.flags == 0U) {
        result = fs_change_to(disc->path, 1U);
    }
    if (result != PS1_MMCE_FS_RESULT_OK) {
        ps1_fs_close_view_files();
        if (fs_change_to(disc->path, was) != PS1_MMCE_FS_RESULT_OK) {
            ps1_fs_close_view_files();
            ps1_mmce_fs_disc_unmount(); /* never the wrong one, nor one without its overlay */
        }
    }
    fs_op_data.result = result;
}

/* One ring block of the active sector stream; same publication rules as a
   file read (a short block ends the stream with fs_op_data.result). */
static bool fs_read_sectors_next_block(void) {
    if (ps1_fs_find_delivered_handle(fs_op_data.handle, FS_HANDLE_DISC) == NULL) {
        fs_op_data.result = PS1_MMCE_FS_RESULT_BAD_HANDLE;
        return true;
    }
    if (fs_op_data.bytes_read >= fs_op_data.length) {
        fs_op_data.result = PS1_MMCE_FS_RESULT_OK;
        return true;
    }
    uint8_t head = fs_op_data.head_idx;
    if (__atomic_load_n(&fs_op_data.buffer_state[head], __ATOMIC_ACQUIRE) != PS1_MMCE_FS_BUFFER_NOT_READY) {
        return false;
    }
    if (fs_op_data.bytes_read == 0U && !fs_disc_stream_started) {
        uint16_t size = ps1_mmce_fs_disc_format_size(fs_op_data.flags);
        ps1_mmce_fs_result_t begin = ps1_mmce_fs_disc_begin((uint32_t)fs_op_data.offset,
                                                            size ? fs_op_data.length / size : 0U, fs_op_data.flags);
        fs_disc_stream_started = true;
        if (begin != PS1_MMCE_FS_RESULT_OK) {
            fs_op_data.result = begin;
            ps1_fs_publish_read_buffer(head, 0U, false);
            return true;
        }
    }
    uint32_t wanted = fs_op_data.length - fs_op_data.bytes_read;
    if (wanted > PS1_MMCE_FS_BLOCK_SIZE) {
        wanted = PS1_MMCE_FS_BLOCK_SIZE;
    }
    ps1_mmce_fs_result_t result = PS1_MMCE_FS_RESULT_OK;
    uint16_t got = ps1_mmce_fs_disc_fill((uint8_t*)fs_op_data.buffer[head], (uint16_t)wanted, fs_op_data.bytes_read, &result);
    bool full_block = got == wanted && result == PS1_MMCE_FS_RESULT_OK;
    fs_op_data.bytes_read += got;
    if (!full_block) {
        /* The first sector is in range (checked at begin), so RANGE here is
           the lead-out: the readable prefix ends with EOF. */
        fs_op_data.result = result == PS1_MMCE_FS_RESULT_OK || result == PS1_MMCE_FS_RESULT_RANGE
                                ? PS1_MMCE_FS_RESULT_EOF : result;
    }
    ps1_fs_publish_read_buffer(head, got, full_block);
    fs_op_data.head_idx = (uint8_t)((head + 1U) % PS1_MMCE_FS_BUFFER_COUNT);
    return !full_block || fs_op_data.bytes_read == fs_op_data.length;
}

bool ps1_fs_fill_sector_ring(void) {
    bool complete = false;
    for (unsigned blocks = 0U; blocks < PS1_MMCE_FS_BUFFER_COUNT && !complete; ++blocks) {
        if (ps1_fs_abort_requested()) {
            break;
        }
        uint8_t before = fs_op_data.head_idx;
        complete = fs_read_sectors_next_block();
        if (!complete && fs_op_data.head_idx == before) {
            break; /* ring full */
        }
    }
    if (complete) {
        fs_disc_stream_started = false;
    }
    return complete;
}

/* SET_DISC_OVERLAY: handle = disc handle, path[0][0..3] = tag, length = guard. */
void ps1_fs_set_overlay(void) {
    char tag[4];
    memcpy(tag, (const char*)fs_op_data.path[0], 4);
    ps1_fs_ra_drop(); /* a SECT view read ahead without it */
    fs_op_data.result = PS1_MMCE_FS_RESULT_BAD_HANDLE;
    if (ps1_fs_find_delivered_handle(fs_op_data.handle, FS_HANDLE_DISC) != NULL) {
        fs_op_data.result = ps1_mmce_fs_disc_set_overlay(tag, fs_op_data.length);
        if (fs_op_data.result != PS1_MMCE_FS_RESULT_OK) {
            memset(tag, 0, sizeof(tag));
        }
        disc_overlay_t* set = &fs_disc_overlay[fs_disc_number - 1U];
        memcpy(set->tag, tag, 4);
        set->guard = fs_op_data.length;
    }
}
