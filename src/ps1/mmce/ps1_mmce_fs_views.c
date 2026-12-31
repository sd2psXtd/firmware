/* Blob views: file handles on a part of the mounted image, and file I/O for
   both kinds of file handle. */
#include "ps1_mmce_fs_internal.h"

#include <fcntl.h>
#include <stdio.h>
#include <string.h>

#include "ps1_mmce_fs_disc.h"
#include "sd.h"

/* CLOSE_FILE on a view: replace commits the blob, a modified update view
   refreshes its CRC. discard: CLOSE_DISC / reset, nothing is committed. */
ps1_mmce_fs_result_t ps1_fs_close_view(fs_handle_t* view, bool discard) {
    ps1_mmce_fs_result_t result = PS1_MMCE_FS_RESULT_OK;
    if (!discard && (view->access == FS_VIEW_REPLACE || (view->access == FS_VIEW_UPDATE && view->modified))) {
        result = ps1_mmce_fs_disc_commit(view->fd, view->tag, (uint32_t)view->base, (uint32_t)view->size);
    }
    if (view->access != FS_VIEW_READ) {
        sd_flush(view->fd);
    }
    if (sd_close(view->fd) && result == PS1_MMCE_FS_RESULT_OK) {
        result = PS1_MMCE_FS_RESULT_IO_ERROR;
    }
    ps1_fs_invalidate_handle(view);
    return result;
}

void ps1_fs_close_views(bool undelivered_only) {
    for (uint8_t i = 0U; i < PS1_MMCE_FS_MAX_VIEWS; ++i) {
        if (fs_views[i].used && (!undelivered_only || !fs_views[i].delivered)) {
            ps1_fs_close_view(&fs_views[i], true);
        }
    }
}

bool ps1_fs_writing_view_open(void) {
    for (unsigned i = 0U; i < PS1_MMCE_FS_MAX_VIEWS; ++i) {
        if (fs_views[i].used && fs_views[i].access != FS_VIEW_READ) {
            return true;
        }
    }
    return false;
}

/* Fills in a view on the blob of the image that is mounted now. */
static ps1_mmce_fs_result_t fs_prepare_view(fs_handle_t* view, uint8_t access, const char tag[4]) {
    const char* image = ps1_mmce_fs_disc_path();
    bool sect = !memcmp(tag, "SECT", 4);
    if (image == NULL) {
        return PS1_MMCE_FS_RESULT_BAD_HANDLE;
    }
    if (sect && access != FS_VIEW_READ) {
        return PS1_MMCE_FS_RESULT_ACCESS;
    }
    /* One writing view per disc: each SdFat file object writes its own idea
       of the file size back on sync. */
    if (access != FS_VIEW_READ && ps1_fs_writing_view_open()) {
        return PS1_MMCE_FS_RESULT_ACCESS;
    }
    view->fd = sd_open(image, access ? O_RDWR : O_RDONLY);
    if (view->fd < 0) {
        return access ? PS1_MMCE_FS_RESULT_ACCESS : PS1_MMCE_FS_RESULT_IO_ERROR;
    }
    ps1_mmce_fs_result_t result = PS1_MMCE_FS_RESULT_OK;
    uint32_t offset = 0U, size = 0U;
    if (sect) {
        ps1_mmce_fs_disc_sectors(&view->base, &view->size);
        view->sectors = true;
    } else if (access == FS_VIEW_REPLACE) {
        view->base = (sd_filesize64(view->fd) + 4095U) & ~(uint64_t)4095U;
        view->size = 0U;
        if (view->base >= UINT32_MAX) {
            result = PS1_MMCE_FS_RESULT_NO_SPACE;
        }
    } else {
        result = ps1_mmce_fs_disc_find_blob(view->fd, tag, &offset, &size);
        view->base = offset;
        view->size = size;
    }
    view->access = access;
    memcpy(view->tag, tag, 4);
    view->view = true;
    if (result == PS1_MMCE_FS_RESULT_OK && ps1_fs_io_seek(view, 0U) != 0) {
        result = PS1_MMCE_FS_RESULT_IO_ERROR;
    }
    snprintf(view->path, sizeof(view->path), "%s", image);
    return result;
}

/* OPEN_DISC_BLOB: handle = disc handle, flags = access, path[0][0..3] = tag. */
void ps1_fs_open_blob(void) {
    uint8_t access = fs_op_data.flags, disc_handle = fs_op_data.handle;
    char tag[4];
    memcpy(tag, (const char*)fs_op_data.path[0], 4);
    fs_op_data.handle = 0xFFU;
    ps1_fs_close_undelivered_handles();
    ps1_mmce_fs_result_t result = PS1_MMCE_FS_RESULT_OK;
    int slot = -1;
    for (int i = 0; i < (int)PS1_MMCE_FS_MAX_VIEWS && slot < 0; ++i) {
        if (!fs_views[i].used) {
            slot = i;
        }
    }
    if (ps1_fs_find_delivered_handle(disc_handle, FS_HANDLE_DISC) == NULL) {
        result = PS1_MMCE_FS_RESULT_BAD_HANDLE;
    } else if (access > FS_VIEW_UPDATE) {
        result = PS1_MMCE_FS_RESULT_INVALID;
    } else if (slot < 0) {
        result = PS1_MMCE_FS_RESULT_NO_HANDLES;
    }
    if (result == PS1_MMCE_FS_RESULT_OK) {
        fs_handle_t* view = &fs_views[slot];
        ps1_fs_invalidate_handle(view);
        result = fs_prepare_view(view, access, tag);
        if (result == PS1_MMCE_FS_RESULT_OK) {
            view->used = true;
            view->delivered = false;
            view->readable = true;
            view->writable = access != FS_VIEW_READ;
            view->type = FS_HANDLE_FILE;
            fs_op_data.handle = (uint8_t)(PS1_MMCE_FS_FIRST_VIEW + slot);
            if (ps1_fs_abort_requested()) {
                ps1_fs_close_view(view, true);
                fs_op_data.handle = 0xFFU;
                result = PS1_MMCE_FS_RESULT_INTERNAL;
            }
        } else {
            if (view->fd >= 0) {
                sd_close(view->fd);
            }
            ps1_fs_invalidate_handle(view);
        }
    }
    fs_op_data.result = result;
}

void ps1_fs_close_view_files(void) {
    for (uint8_t i = 0U; i < PS1_MMCE_FS_MAX_VIEWS; ++i) {
        if (fs_views[i].used && fs_views[i].fd >= 0) {
            sd_close(fs_views[i].fd);
            fs_views[i].fd = -1;
        }
    }
}

/* The same views on the image that is mounted now. */
ps1_mmce_fs_result_t ps1_fs_reopen_views(void) {
    ps1_mmce_fs_result_t result = PS1_MMCE_FS_RESULT_OK;
    for (unsigned i = 0U; result == PS1_MMCE_FS_RESULT_OK && i < PS1_MMCE_FS_MAX_VIEWS; ++i) {
        if (fs_views[i].used) {
            char tag[4];
            memcpy(tag, fs_views[i].tag, 4);
            result = fs_prepare_view(&fs_views[i], FS_VIEW_READ, tag);
            if (result == PS1_MMCE_FS_RESULT_NOT_FOUND) {
                result = PS1_MMCE_FS_RESULT_OK; /* this image has no such blob: an empty view */
            }
        }
    }
    return result;
}

/* File I/O for public file handles and views. A view's descriptor position
   is absolute; these translate and bound it. */
uint64_t ps1_fs_io_tell(fs_handle_t* handle) {
    uint64_t at = sd_tell64(handle->fd);
    return handle->view ? (at > handle->base ? at - handle->base : 0U) + handle->window : at;
}

uint64_t ps1_fs_io_size(fs_handle_t* handle) {
    return handle->view ? handle->size : sd_filesize64(handle->fd);
}

/* SdFat cannot seek past the end of a file: a replace view grows the file
   with zeros up to the target first. */
static bool fs_io_extend(fs_handle_t* handle, uint64_t absolute) {
    static const uint8_t zeros[64];
    uint64_t end = sd_filesize64(handle->fd);
    if (absolute <= end) {
        return true;
    }
    if (sd_seek64(handle->fd, (int64_t)end, SEEK_SET) != 0) {
        return false;
    }
    while (end < absolute) {
        uint32_t n = absolute - end < sizeof(zeros) ? (uint32_t)(absolute - end) : (uint32_t)sizeof(zeros);
        uint32_t written = 0U;
        if (sd_write_once(handle->fd, zeros, n, &written) != 0 || written != n) {
            return false;
        }
        end += n;
    }
    return true;
}

int ps1_fs_io_seek(fs_handle_t* handle, uint64_t target) {
    if (!handle->view) {
        return sd_seek64(handle->fd, (int64_t)target, SEEK_SET);
    }
    handle->window = handle->sectors ? ps1_mmce_fs_disc_window() : 0U;
    if (target < handle->window) {
        handle->window = 0U;
    }
    target -= handle->window;
    uint64_t absolute = handle->base + target;
    if (handle->access == FS_VIEW_REPLACE) {
        if (absolute > UINT32_MAX || !fs_io_extend(handle, absolute)) {
            return -1;
        }
    } else if (target > handle->size) {
        absolute = handle->base + handle->size; /* reads there give EOF */
    }
    return sd_seek64(handle->fd, (int64_t)absolute, SEEK_SET);
}

int ps1_fs_io_read(fs_handle_t* handle, void* buffer, uint32_t count) {
    uint64_t at = 0U;
    if (handle->view) {
        at = ps1_fs_io_tell(handle);
        uint64_t left = at - handle->window < handle->size ? handle->size - (at - handle->window) : 0U;
        if (count > left) {
            count = (uint32_t)left;
        }
        if (count == 0U) {
            return 0;
        }
    }
    int got = sd_read(handle->fd, buffer, count);
    if (got > 0 && handle->sectors) {
        ps1_mmce_fs_result_t result;
        uint32_t usable = ps1_mmce_fs_disc_overlay_apply((uint32_t)at, buffer, (uint32_t)got, &result);
        if (result != PS1_MMCE_FS_RESULT_OK) {
            /* What comes before a guarded sector is delivered. */
            got = ps1_fs_io_seek(handle, at + usable) == 0 && usable != 0U ? (int)usable : -1;
        }
    }
    return got;
}

int ps1_fs_io_write(fs_handle_t* handle, const void* buffer, uint32_t count, uint32_t* written) {
    *written = 0U;
    if (handle->view) {
        uint64_t at = ps1_fs_io_tell(handle);
        uint64_t limit = handle->access == FS_VIEW_UPDATE ? handle->size : (uint64_t)UINT32_MAX - handle->base;
        if (at >= limit || count > limit - at) {
            return -1; /* update: the blob's size is fixed */
        }
    }
    int error = sd_write_once(handle->fd, buffer, count, written);
    if (handle->view && *written) {
        uint64_t end = ps1_fs_io_tell(handle);
        handle->modified = true;
        if (end > handle->size) {
            handle->size = end;
        }
    }
    return error;
}
