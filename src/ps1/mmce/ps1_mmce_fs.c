#include "ps1_mmce_fs.h"

#include <fcntl.h>
#include <limits.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>

#include "pico.h"
#include "pico/critical_section.h"
#include "pico/time.h"
#include "ps1_mmce_fs_seek.h"
#include "ps1_mmce_fs_disc.h"
#include "ps1_mmce_fs_playlist.h"
#include "sd.h"
#include "bigmem.h"

#define PS1_MMCE_FS_PHYSICAL_PATH_MAX 256U
#define PS1_MMCE_FS_SUPPORTED_FLAGS   0x3FU

#define PS1_MMCE_FS_OPEN_ACCESS_MASK 0x03U
#define PS1_MMCE_FS_OPEN_APPEND      0x04U
#define PS1_MMCE_FS_OPEN_CREATE      0x08U
#define PS1_MMCE_FS_OPEN_TRUNCATE    0x10U
#define PS1_MMCE_FS_OPEN_EXCLUSIVE   0x20U

typedef enum {
    FS_HANDLE_NONE,
    FS_HANDLE_FILE,
    FS_HANDLE_DIRECTORY,
    FS_HANDLE_DISC, /* mounted disc image; fd unused (-1) */
} fs_handle_type_t;

typedef struct {
    bool used;
    volatile bool delivered;
    bool readable;
    bool writable;
    bool directory_eof;
    fs_handle_type_t type;
    int fd;
    /* Blob view (OPEN_DISC_BLOB): a FILE handle on [base, base + size) of the
       mounted image, with a descriptor of its own but no public handle slot. */
    bool view;
    bool modified;
    uint8_t access; /* 0 read, 1 replace, 2 update */
    char tag[4];
    uint64_t base, size;
    bool sectors;    /* the SECT view */
    uint32_t window; /* SECT: added to its position (ps1_mmce_fs_disc_window) */
    char path[PS1_MMCE_FS_PHYSICAL_PATH_MAX];
} fs_handle_t;

/* Core 0 owns storage execution; Core 1 prepares requests and consumes results. */
#if WITH_PSRAM
/* After the dirty heap and READ_AT ring, before the PS2 dirty bitmap.
 * Reinitialized on every PS1 entry. No handle survives mode teardown. */
typedef struct __attribute__((may_alias)) {
    volatile ps1_mmce_fs_op_data_t op;
    fs_handle_t handles[PS1_MMCE_FS_MAX_HANDLES];
    fs_handle_t views[PS1_MMCE_FS_MAX_VIEWS];
} fs_workspace_t;
#define FS_WORK_OFFSET (FS_RA_OFFSET + FS_RA_SIZE)
#define FS_WORK (*(fs_workspace_t *)(void *)((uint8_t *)&bigmem + FS_WORK_OFFSET))
#define fs_op_data (FS_WORK.op)
#define fs_handles (FS_WORK.handles)
#define fs_views (FS_WORK.views)
#else
static volatile ps1_mmce_fs_op_data_t fs_op_data;
static fs_handle_t fs_handles[PS1_MMCE_FS_MAX_HANDLES];
static fs_handle_t fs_views[PS1_MMCE_FS_MAX_VIEWS];
#endif
static _Atomic uint32_t fs_operation;
static volatile bool fs_abort_request;
static volatile bool fs_abort_in_progress;
/* An aborted staged read must not leave the delivered handle at an
   unpredictable offset after Core 0 has already prefetched SD data. */
static uint64_t fs_read_origin;
static uint8_t fs_read_origin_handle;
static bool fs_read_origin_valid;

critical_section_t ps1_mmce_fs_crit;

static ps1_mmce_fs_ra_t fs_ra;

#if WITH_PSRAM
/* PS1 mode uses only bigmem.ps1; the rest of the union (PS2 dirty tracking)
   is idle until a switch to PS2 mode, which first resets this module. */
#define FS_RA_OFFSET 4096U
#define FS_RA_SIZE   16384U
_Static_assert(sizeof(((bigmem_t*)0)->ps1) <= FS_RA_OFFSET, "READ_AT ring overlaps bigmem.ps1");
_Static_assert(FS_WORK_OFFSET + sizeof(fs_workspace_t) <= sizeof(bigmem.ps2.dirty_heap), "PS1 workspace overlaps dirty bitmap");
#else
#define FS_RA_SIZE (PS1_MMCE_FS_BUFFER_COUNT * PS1_MMCE_FS_BLOCK_SIZE)
#endif
_Static_assert((FS_RA_SIZE & (FS_RA_SIZE - 1U)) == 0U, "READ_AT ring size must be a power of two");
#define FS_RA_CHUNK 512U   /* bytes per SD read: bounds ps1_mmce_fs_ra_quiesce */
static bool fs_disc_stream_started;
/* The mounted image's number in its playlist, 1 without one, and the overlay
   that the client set on each image (SET_DISC_OVERLAY). */
#define FS_DISCS_MAX 16U
static uint8_t fs_disc_number;
static struct { char tag[4]; uint32_t guard; } fs_disc_overlay[FS_DISCS_MAX];
static bool fs_root_ready;
static bool fs_initialized;

static void fs_ra_drop(void) {
    fs_ra.handle = 0U;
    fs_ra.state = PS1_MMCE_FS_RA_IDLE;
    __atomic_store_n(&fs_ra.kill, false, __ATOMIC_SEQ_CST);
}

static void fs_ra_setup(void) {
#if WITH_PSRAM
    fs_ra.buffer = (uint8_t*)&bigmem + FS_RA_OFFSET;
#else
    fs_ra.buffer = (uint8_t*)fs_op_data.buffer;
#endif
    fs_ra.mask = FS_RA_SIZE - 1U;
    fs_ra.busy = false;
    fs_ra_drop();
}

static fs_handle_t* fs_slot_of(uint8_t public_handle) {
    if (public_handle >= PS1_MMCE_FS_FIRST_VIEW && public_handle < PS1_MMCE_FS_FIRST_VIEW + PS1_MMCE_FS_MAX_VIEWS) {
        return &fs_views[public_handle - PS1_MMCE_FS_FIRST_VIEW];
    }
    return public_handle != 0U && public_handle <= PS1_MMCE_FS_MAX_HANDLES ? &fs_handles[public_handle - 1U] : NULL;
}

static fs_handle_t* fs_find_delivered_handle(uint8_t public_handle, fs_handle_type_t type) {
    fs_handle_t* handle = NULL;
    if (fs_slot_of(public_handle) != NULL) {
        fs_handle_t* candidate = fs_slot_of(public_handle);
        if (candidate->used && candidate->delivered && candidate->type == type) {
            handle = candidate;
        }
    }
    return handle;
}

static int fs_find_free_handle_slot(void) {
    int slot = -1;
    for (uint8_t i = 0U; i < PS1_MMCE_FS_MAX_HANDLES && slot < 0; ++i) {
        if (!fs_handles[i].used) {
            slot = i;
        }
    }
    return slot;
}

static void fs_invalidate_handle(fs_handle_t* handle) {
    memset(handle, 0, sizeof(*handle));
    handle->fd = -1;
}

/* CLOSE_FILE on a view: replace commits the blob, a modified update view
   refreshes its CRC. discard: CLOSE_DISC / reset, nothing is committed. */
static ps1_mmce_fs_result_t fs_close_view(fs_handle_t* view, bool discard) {
    ps1_mmce_fs_result_t result = PS1_MMCE_FS_RESULT_OK;
    if (!discard && (view->access == 1U || (view->access == 2U && view->modified))) {
        result = ps1_mmce_fs_disc_commit(view->fd, view->tag, (uint32_t)view->base, (uint32_t)view->size);
    }
    if (view->access != 0U) {
        sd_flush(view->fd);
    }
    if (sd_close(view->fd) && result == PS1_MMCE_FS_RESULT_OK) {
        result = PS1_MMCE_FS_RESULT_IO_ERROR;
    }
    fs_invalidate_handle(view);
    return result;
}

static void fs_close_views(bool undelivered_only) {
    for (uint8_t i = 0U; i < PS1_MMCE_FS_MAX_VIEWS; ++i) {
        if (fs_views[i].used && (!undelivered_only || !fs_views[i].delivered)) {
            fs_close_view(&fs_views[i], true);
        }
    }
}

static ps1_mmce_fs_result_t fs_close_handle(fs_handle_t* handle) {
    ps1_mmce_fs_result_t result = PS1_MMCE_FS_RESULT_OK;
    if (handle->used && handle->view) {
        result = fs_close_view(handle, false);
    } else if (handle->used && handle->type == FS_HANDLE_DISC) {
        fs_close_views(false); /* views end with their disc; uncommitted blobs are discarded */
        ps1_mmce_fs_disc_unmount();
        fs_invalidate_handle(handle);
    } else if (handle->used) {
        if (handle->type == FS_HANDLE_FILE) {
            sd_flush(handle->fd);
        }
        int close_error = sd_close(handle->fd);
        /* Close relinquishes the descriptor even when syncing reports an error. */
        fs_invalidate_handle(handle);
        result = close_error ? PS1_MMCE_FS_RESULT_IO_ERROR : PS1_MMCE_FS_RESULT_OK;
    }
    return result;
}

/* Returns IO_ERROR if a file failed to sync; every handle is released anyway. */
static ps1_mmce_fs_result_t fs_close_all_handles(void) {
    ps1_mmce_fs_result_t result = PS1_MMCE_FS_RESULT_OK;
    fs_close_views(false);
    for (uint8_t i = 0U; i < PS1_MMCE_FS_MAX_HANDLES; ++i) {
        if (fs_close_handle(&fs_handles[i]) != PS1_MMCE_FS_RESULT_OK) {
            result = PS1_MMCE_FS_RESULT_IO_ERROR;
        }
    }
    return result;
}

/* Closes handles that were published but never delivered to the client. They
   can only be orphans from a dead transfer, so they are reclaimed on the next
   open and on abort. */
static void fs_close_undelivered_handles(void) {
    fs_close_views(true);
    for (uint8_t i = 0U; i < PS1_MMCE_FS_MAX_HANDLES; ++i) {
        fs_handle_t* handle = &fs_handles[i];
        if (handle->used && !handle->delivered) {
            fs_close_handle(handle);
        }
    }
}

static void fs_clear_buffer_states(void) {
    memset((void*)fs_op_data.buffer_state, PS1_MMCE_FS_BUFFER_NOT_READY, sizeof(fs_op_data.buffer_state));
}

static bool fs_build_path(const char* relative, char* physical, size_t physical_size) {
    int length = 0;

    if (relative[0] == '\0') {
        length = snprintf(physical, physical_size, "/");
    } else {
        length = snprintf(physical, physical_size, "/%s", relative);
    }

    return length >= 0 && (size_t)length < physical_size;
}

static bool fs_path_is_open(const char* physical) {
    bool is_open = false;
    for (uint8_t i = 0U; i < PS1_MMCE_FS_MAX_HANDLES && !is_open; ++i) {
        is_open = fs_handles[i].used && strcmp(fs_handles[i].path, physical) == 0;
    }
    const char* image = ps1_mmce_fs_disc_path(); /* not the handle's path if that is a playlist */
    return is_open || (image != NULL && strcmp(image, physical) == 0);
}

static bool fs_open_flags_valid(uint8_t flags) {
    uint8_t access = flags & PS1_MMCE_FS_OPEN_ACCESS_MASK;
    bool writable = access == 1U || access == 2U;
    bool valid = (flags & ~PS1_MMCE_FS_SUPPORTED_FLAGS) == 0U && access != 3U;
    if ((flags & (PS1_MMCE_FS_OPEN_APPEND | PS1_MMCE_FS_OPEN_CREATE | PS1_MMCE_FS_OPEN_TRUNCATE)) != 0U && !writable) {
        valid = false;
    }
    if ((flags & PS1_MMCE_FS_OPEN_EXCLUSIVE) != 0U && (flags & PS1_MMCE_FS_OPEN_CREATE) == 0U) {
        valid = false;
    }
    return valid;
}

static int fs_native_open_flags(uint8_t flags) {
    int native_flags = O_RDWR;

    uint8_t access = flags & PS1_MMCE_FS_OPEN_ACCESS_MASK;
    if (access == 0U) {
        native_flags = O_RDONLY;
    } else if (access == 1U) {
        native_flags = O_WRONLY;
    }
    if ((flags & PS1_MMCE_FS_OPEN_APPEND) != 0U) {
        native_flags |= O_APPEND;
    }
    if ((flags & PS1_MMCE_FS_OPEN_CREATE) != 0U) {
        native_flags |= O_CREAT;
    }
    if ((flags & PS1_MMCE_FS_OPEN_TRUNCATE) != 0U) {
        native_flags |= O_TRUNC;
    }
    if ((flags & PS1_MMCE_FS_OPEN_EXCLUSIVE) != 0U) {
        native_flags |= O_EXCL;
    }
    return native_flags;
}

static void fs_publish_handle(int slot, int fd, fs_handle_type_t type, const char* path, uint8_t flags) {
    fs_handle_t* handle = &fs_handles[slot];
    uint8_t access = flags & PS1_MMCE_FS_OPEN_ACCESS_MASK;

    memset(handle, 0, sizeof(*handle));
    handle->used = true;
    handle->delivered = false;
    handle->readable = type == FS_HANDLE_DIRECTORY || access == 0U || access == 2U;
    handle->writable = type == FS_HANDLE_FILE && (access == 1U || access == 2U);
    handle->type = type;
    handle->fd = fd;
    snprintf(handle->path, sizeof(handle->path), "%s", path);

    fs_op_data.handle = (uint8_t)(slot + 1U);
    fs_op_data.result = PS1_MMCE_FS_RESULT_OK;
}

static ps1_mmce_fs_result_t fs_validate_open_file_path(char* physical, size_t capacity) {
    ps1_mmce_fs_result_t result = PS1_MMCE_FS_RESULT_OK;
    if (!fs_root_ready) {
        result = PS1_MMCE_FS_RESULT_IO_ERROR;
    } else if (!fs_open_flags_valid(fs_op_data.flags)) {
        result = PS1_MMCE_FS_RESULT_INVALID;
    } else if (!fs_build_path((const char*)fs_op_data.path[0], physical, capacity)) {
        result = PS1_MMCE_FS_RESULT_NAME_TOO_LONG;
    }
    return result;
}

/* A path to create whose parent directory does not exist is NOT_FOUND,
   not an I/O failure. */
static bool fs_parent_missing(const char* physical) {
    char parent[PS1_MMCE_FS_PHYSICAL_PATH_MAX];
    const char* slash = strrchr(physical, '/');
    size_t length = slash ? (size_t)(slash - physical) : 0U;
    if (length == 0U || length >= sizeof(parent)) {
        return false; /* the root */
    }
    memcpy(parent, physical, length);
    parent[length] = '\0';
    return sd_exists(parent) == 0;
}

static ps1_mmce_fs_result_t fs_validate_open_file_existence(const char* physical) {
    bool exists = sd_exists(physical) != 0;
    ps1_mmce_fs_result_t result = PS1_MMCE_FS_RESULT_OK;
    if (!exists && ((fs_op_data.flags & PS1_MMCE_FS_OPEN_CREATE) == 0U || fs_parent_missing(physical))) {
        result = PS1_MMCE_FS_RESULT_NOT_FOUND;
    } else if (exists && (fs_op_data.flags & PS1_MMCE_FS_OPEN_EXCLUSIVE) != 0U) {
        result = PS1_MMCE_FS_RESULT_EXISTS;
    }
    return result;
}

/* The caller owns descriptor cleanup, including a successful open of the wrong type. */
static ps1_mmce_fs_result_t fs_open_descriptor(const char* physical, fs_handle_type_t type, uint8_t flags, int* descriptor) {
    int native_flags = type == FS_HANDLE_FILE ? fs_native_open_flags(flags) : O_RDONLY;
    *descriptor = sd_open(physical, native_flags);
    ps1_mmce_fs_result_t result = PS1_MMCE_FS_RESULT_IO_ERROR;
    if (*descriptor >= 0) {
        bool is_directory = sd_is_dir(*descriptor);
        result = is_directory == (type == FS_HANDLE_DIRECTORY) ? PS1_MMCE_FS_RESULT_OK : PS1_MMCE_FS_RESULT_INVALID;
    }
    return result;
}

static ps1_mmce_fs_result_t fs_cancel_undelivered_open(int slot) {
    ps1_mmce_fs_result_t result = PS1_MMCE_FS_RESULT_OK;
    if (__atomic_load_n(&fs_abort_request, __ATOMIC_ACQUIRE)) {
        fs_close_handle(&fs_handles[slot]);
        fs_op_data.handle = 0xFFU;
        result = PS1_MMCE_FS_RESULT_INTERNAL;
    }
    return result;
}

/* A temporary descriptor is closed here unless publication transfers ownership. */
static ps1_mmce_fs_result_t fs_open_handle(const char* physical, fs_handle_type_t type, uint8_t flags) {
    int slot = fs_find_free_handle_slot();
    int descriptor = -1;
    ps1_mmce_fs_result_t result = PS1_MMCE_FS_RESULT_NO_HANDLES;
    if (slot >= 0) {
        result = fs_open_descriptor(physical, type, flags, &descriptor);
    }
    if (result == PS1_MMCE_FS_RESULT_OK) {
        fs_publish_handle(slot, descriptor, type, physical, flags);
        descriptor = -1;
        result = fs_cancel_undelivered_open(slot);
    }
    if (descriptor >= 0) {
        sd_close(descriptor);
    }
    return result;
}

static void fs_open_file(void) {
    char physical[PS1_MMCE_FS_PHYSICAL_PATH_MAX];
    fs_op_data.handle = 0xFFU;
    ps1_mmce_fs_result_t result = fs_validate_open_file_path(physical, sizeof(physical));
    if (result == PS1_MMCE_FS_RESULT_OK) {
        fs_close_undelivered_handles();
        result = fs_validate_open_file_existence(physical);
    }
    if (result == PS1_MMCE_FS_RESULT_OK) {
        result = fs_open_handle(physical, FS_HANDLE_FILE, fs_op_data.flags);
    }
    fs_op_data.result = result;
}

static void fs_close_delivered_handle(fs_handle_type_t type) {
    fs_handle_t* handle = fs_find_delivered_handle(fs_op_data.handle, type);
    ps1_mmce_fs_result_t result = PS1_MMCE_FS_RESULT_BAD_HANDLE;
    if (handle != NULL) {
        result = fs_close_handle(handle);
    }
    fs_op_data.result = result;
}

static void fs_close_file(void) {
    fs_close_delivered_handle(FS_HANDLE_FILE);
}

/* CLOSE_ALL: a client starting up drops whatever an earlier one left open. */
static void fs_close_all(void) {
    fs_ra_drop();
    fs_op_data.result = fs_close_all_handles();
}

/* ---- Disc image commands (experimental) ---- */

static void fs_publish_read_buffer(uint8_t head, uint16_t bytes_read, bool full_block);

/* Mounts image number of the playlist at path; an image is a list of one. */
static ps1_mmce_fs_result_t fs_mount_number(const char* path, unsigned number) {
    char physical[PS1_MMCE_FS_PHYSICAL_PATH_MAX];
    ps1_mmce_fs_result_t result = number <= (ps1_mmce_fs_is_playlist(path) ? FS_DISCS_MAX : 1U)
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

static void fs_open_disc(void) {
    char physical[PS1_MMCE_FS_PHYSICAL_PATH_MAX];
    ps1_mmce_fs_result_t result = PS1_MMCE_FS_RESULT_OK;
    fs_op_data.handle = 0xFFU;
    if (!fs_root_ready) {
        result = PS1_MMCE_FS_RESULT_IO_ERROR;
    } else if (!fs_build_path((const char*)fs_op_data.path[0], physical, sizeof(physical))) {
        result = PS1_MMCE_FS_RESULT_NAME_TOO_LONG;
    }
    if (result == PS1_MMCE_FS_RESULT_OK) {
        fs_close_undelivered_handles();
    }
    int slot = fs_find_free_handle_slot();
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
        fs_publish_handle(slot, -1, FS_HANDLE_DISC, physical, 0U);
        result = fs_cancel_undelivered_open(slot);
    }
    fs_op_data.result = result;
}

static void fs_close_disc(void) {
    fs_close_delivered_handle(FS_HANDLE_DISC);
}

static int fs_io_seek(fs_handle_t* handle, uint64_t target);

/* OPEN_DISC_BLOB: handle = disc handle, flags = access, path[0][0..3] = tag. */
static ps1_mmce_fs_result_t fs_prepare_view(fs_handle_t* view, uint8_t access, const char tag[4]) {
    const char* image = ps1_mmce_fs_disc_path();
    bool sect = !memcmp(tag, "SECT", 4);
    if (image == NULL) {
        return PS1_MMCE_FS_RESULT_BAD_HANDLE;
    }
    if (sect && access != 0U) {
        return PS1_MMCE_FS_RESULT_ACCESS;
    }
    /* One writing view per disc: each SdFat file object writes its own idea
       of the file size back on sync. */
    for (uint8_t i = 0U; access != 0U && i < PS1_MMCE_FS_MAX_VIEWS; ++i) {
        if (fs_views[i].used && fs_views[i].access != 0U) {
            return PS1_MMCE_FS_RESULT_ACCESS;
        }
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
    } else if (access == 1U) {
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
    if (result == PS1_MMCE_FS_RESULT_OK && fs_io_seek(view, 0U) != 0) {
        result = PS1_MMCE_FS_RESULT_IO_ERROR;
    }
    snprintf(view->path, sizeof(view->path), "%s", image);
    return result;
}

static void fs_open_blob(void) {
    uint8_t access = fs_op_data.flags, disc_handle = fs_op_data.handle;
    char tag[4];
    memcpy(tag, (const char*)fs_op_data.path[0], 4);
    fs_op_data.handle = 0xFFU;
    fs_close_undelivered_handles();
    ps1_mmce_fs_result_t result = PS1_MMCE_FS_RESULT_OK;
    int slot = -1;
    for (uint8_t i = 0U; i < PS1_MMCE_FS_MAX_VIEWS && slot < 0; ++i) {
        if (!fs_views[i].used) {
            slot = i;
        }
    }
    if (fs_find_delivered_handle(disc_handle, FS_HANDLE_DISC) == NULL) {
        result = PS1_MMCE_FS_RESULT_BAD_HANDLE;
    } else if (access > 2U) {
        result = PS1_MMCE_FS_RESULT_INVALID;
    } else if (slot < 0) {
        result = PS1_MMCE_FS_RESULT_NO_HANDLES;
    }
    if (result == PS1_MMCE_FS_RESULT_OK) {
        fs_handle_t* view = &fs_views[slot];
        fs_invalidate_handle(view);
        result = fs_prepare_view(view, access, tag);
        if (result == PS1_MMCE_FS_RESULT_OK) {
            view->used = true;
            view->delivered = false;
            view->readable = true;
            view->writable = access != 0U;
            view->type = FS_HANDLE_FILE;
            fs_op_data.handle = (uint8_t)(PS1_MMCE_FS_FIRST_VIEW + slot);
            if (__atomic_load_n(&fs_abort_request, __ATOMIC_ACQUIRE)) {
                fs_close_view(view, true);
                fs_op_data.handle = 0xFFU;
                result = PS1_MMCE_FS_RESULT_INTERNAL;
            }
        } else if (view->fd >= 0) {
            sd_close(view->fd);
            fs_invalidate_handle(view);
        } else {
            fs_invalidate_handle(view);
        }
    }
    fs_op_data.result = result;
}

/* CHANGE_DISC: the image's overlay and the views (their files are closed)
   for image number; on an error nothing is mounted. */
static ps1_mmce_fs_result_t fs_change_to(const char* path, unsigned number) {
    static const char none[4] = {0};
    ps1_mmce_fs_result_t result = fs_mount_number(path, number);
    if (result == PS1_MMCE_FS_RESULT_OK && memcmp(fs_disc_overlay[number - 1U].tag, none, 4) != 0) {
        result = ps1_mmce_fs_disc_set_overlay(fs_disc_overlay[number - 1U].tag, fs_disc_overlay[number - 1U].guard);
    }
    for (uint8_t i = 0U; result == PS1_MMCE_FS_RESULT_OK && i < PS1_MMCE_FS_MAX_VIEWS; ++i) {
        if (fs_views[i].used) {
            char tag[4];
            memcpy(tag, fs_views[i].tag, 4);
            result = fs_prepare_view(&fs_views[i], 0U, tag);
            if (result == PS1_MMCE_FS_RESULT_NOT_FOUND) {
                result = PS1_MMCE_FS_RESULT_OK; /* this image has no such blob: an empty view */
            }
        }
    }
    return result;
}

static void fs_close_view_files(void) {
    for (uint8_t i = 0U; i < PS1_MMCE_FS_MAX_VIEWS; ++i) {
        if (fs_views[i].used && fs_views[i].fd >= 0) {
            sd_close(fs_views[i].fd);
            fs_views[i].fd = -1;
        }
    }
}

/* CHANGE_DISC: handle = disc handle, flags = image number, 0: the next one,
   after the last one the first. If that fails, the old one is mounted again. */
static void fs_change_disc(void) {
    const fs_handle_t* disc = fs_find_delivered_handle(fs_op_data.handle, FS_HANDLE_DISC);
    const unsigned was = fs_disc_number;
    unsigned number = fs_op_data.flags != 0U ? fs_op_data.flags : was + 1U;
    fs_ra_drop();
    fs_disc_stream_started = false;
    fs_close_undelivered_handles();
    fs_op_data.result = PS1_MMCE_FS_RESULT_BAD_HANDLE;
    if (disc == NULL) {
        return;
    }
    for (uint8_t i = 0U; i < PS1_MMCE_FS_MAX_VIEWS; ++i) {
        if (fs_views[i].used && fs_views[i].access != 0U) {
            fs_op_data.result = PS1_MMCE_FS_RESULT_ACCESS; /* an uncommitted blob */
            return;
        }
    }
    fs_close_view_files();
    ps1_mmce_fs_result_t result = fs_change_to(disc->path, number);
    if (result == PS1_MMCE_FS_RESULT_RANGE && fs_op_data.flags == 0U) {
        result = fs_change_to(disc->path, 1U);
    }
    if (result != PS1_MMCE_FS_RESULT_OK) {
        fs_close_view_files();
        if (fs_change_to(disc->path, was) != PS1_MMCE_FS_RESULT_OK) {
            fs_close_view_files();
            ps1_mmce_fs_disc_unmount(); /* never the wrong one, nor one without its overlay */
        }
    }
    fs_op_data.result = result;
}

/* One ring block of the active sector stream; same publication rules as a
   file read (a short block ends the stream with fs_op_data.result). */
static bool fs_read_sectors_next_block(void) {
    if (fs_find_delivered_handle(fs_op_data.handle, FS_HANDLE_DISC) == NULL) {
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
            fs_publish_read_buffer(head, 0U, false);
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
    fs_publish_read_buffer(head, got, full_block);
    fs_op_data.head_idx = (uint8_t)((head + 1U) % PS1_MMCE_FS_BUFFER_COUNT);
    return !full_block || fs_op_data.bytes_read == fs_op_data.length;
}

static bool fs_fill_sector_ring(void) {
    bool complete = false;
    for (unsigned blocks = 0U; blocks < PS1_MMCE_FS_BUFFER_COUNT && !complete; ++blocks) {
        if (__atomic_load_n(&fs_abort_request, __ATOMIC_ACQUIRE)) {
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
static void fs_set_overlay(void) {
    char tag[4];
    memcpy(tag, (const char*)fs_op_data.path[0], 4);
    fs_ra_drop(); /* a SECT view read ahead without it */
    fs_op_data.result = PS1_MMCE_FS_RESULT_BAD_HANDLE;
    if (fs_find_delivered_handle(fs_op_data.handle, FS_HANDLE_DISC) != NULL) {
        fs_op_data.result = ps1_mmce_fs_disc_set_overlay(tag, fs_op_data.length);
        if (fs_op_data.result != PS1_MMCE_FS_RESULT_OK) {
            memset(tag, 0, sizeof(tag));
        }
        memcpy(fs_disc_overlay[fs_disc_number - 1U].tag, tag, 4);
        fs_disc_overlay[fs_disc_number - 1U].guard = fs_op_data.length;
    }
}

bool ps1_mmce_fs_is_disc_handle(uint8_t handle) {
    return fs_find_delivered_handle(handle, FS_HANDLE_DISC) != NULL;
}

/* File I/O for public file handles and views. A view's descriptor position
   is absolute; these translate and bound it. */
static uint64_t fs_io_tell(fs_handle_t* handle) {
    uint64_t at = sd_tell64(handle->fd);
    return handle->view ? (at > handle->base ? at - handle->base : 0U) + handle->window : at;
}

static uint64_t fs_io_size(fs_handle_t* handle) {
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

static int fs_io_seek(fs_handle_t* handle, uint64_t target) {
    if (!handle->view) {
        return sd_seek64(handle->fd, (int64_t)target, SEEK_SET);
    }
    handle->window = handle->sectors ? ps1_mmce_fs_disc_window() : 0U;
    if (target < handle->window) {
        handle->window = 0U;
    }
    target -= handle->window;
    uint64_t absolute = handle->base + target;
    if (handle->access == 1U) {
        if (absolute > UINT32_MAX || !fs_io_extend(handle, absolute)) {
            return -1;
        }
    } else if (target > handle->size) {
        absolute = handle->base + handle->size; /* reads there give EOF */
    }
    return sd_seek64(handle->fd, (int64_t)absolute, SEEK_SET);
}

static int fs_io_read(fs_handle_t* handle, void* buffer, uint32_t count) {
    uint64_t at = 0U;
    if (handle->view) {
        at = fs_io_tell(handle);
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
            got = fs_io_seek(handle, at + usable) == 0 && usable != 0U ? (int)usable : -1;
        }
    }
    return got;
}

static int fs_io_write(fs_handle_t* handle, const void* buffer, uint32_t count, uint32_t* written) {
    *written = 0U;
    if (handle->view) {
        uint64_t at = fs_io_tell(handle);
        uint64_t limit = handle->access == 2U ? handle->size : (uint64_t)UINT32_MAX - handle->base;
        if (at >= limit || count > limit - at) {
            return -1; /* update: the blob's size is fixed */
        }
    }
    int error = sd_write_once(handle->fd, buffer, count, written);
    if (handle->view && *written) {
        uint64_t end = fs_io_tell(handle);
        handle->modified = true;
        if (end > handle->size) {
            handle->size = end;
        }
    }
    return error;
}

static ps1_mmce_fs_result_t fs_validate_file_transfer(fs_handle_t* handle, bool writing, uint32_t maximum) {
    ps1_mmce_fs_result_t result = PS1_MMCE_FS_RESULT_OK;
    if (handle == NULL) {
        result = PS1_MMCE_FS_RESULT_BAD_HANDLE;
    } else if (writing ? !handle->writable : !handle->readable) {
        result = PS1_MMCE_FS_RESULT_ACCESS;
    } else if (fs_op_data.length > maximum) {
        result = PS1_MMCE_FS_RESULT_RANGE;
    }
    return result;
}

static void fs_record_read_origin(fs_handle_t* handle) {
    if (!__atomic_load_n(&fs_read_origin_valid, __ATOMIC_ACQUIRE)) {
        fs_read_origin = sd_tell64(handle->fd);
        fs_read_origin_handle = fs_op_data.handle;
        __atomic_store_n(&fs_read_origin_valid, true, __ATOMIC_RELEASE);
    }
}

static void fs_publish_read_buffer(uint8_t head, uint16_t bytes_read, bool full_block) {
    critical_section_enter_blocking(&ps1_mmce_fs_crit);
    fs_op_data.buffer_length[head] = bytes_read;
    fs_op_data.buffer_state[head] = full_block ? PS1_MMCE_FS_BUFFER_READY : PS1_MMCE_FS_BUFFER_INVALID;
    critical_section_exit(&ps1_mmce_fs_crit);
}

static bool fs_fill_read_buffer(fs_handle_t* handle, uint8_t head) {
    uint32_t requested_bytes = fs_op_data.length - fs_op_data.bytes_read;
    if (requested_bytes > PS1_MMCE_FS_BLOCK_SIZE) {
        requested_bytes = PS1_MMCE_FS_BLOCK_SIZE;
    }
    int read_count = fs_io_read(handle, (void*)fs_op_data.buffer[head], requested_bytes);
    bool complete = read_count < 0;
    if (read_count < 0) {
        fs_op_data.result = PS1_MMCE_FS_RESULT_IO_ERROR;
        fs_publish_read_buffer(head, 0U, false);
    } else {
        bool full_block = read_count == (int)requested_bytes;
        fs_op_data.bytes_read += (uint32_t)read_count;
        if (!full_block) {
            fs_op_data.result = PS1_MMCE_FS_RESULT_EOF;
        }
        fs_publish_read_buffer(head, (uint16_t)read_count, full_block);
        fs_op_data.head_idx = (uint8_t)((head + 1U) % PS1_MMCE_FS_BUFFER_COUNT);
        complete = !full_block || fs_op_data.bytes_read == fs_op_data.length;
    }
    return complete;
}

/* Produces one block without waiting for Core 1. */
static bool fs_read_next_block(void) {
    fs_handle_t* handle = fs_find_delivered_handle(fs_op_data.handle, FS_HANDLE_FILE);
    ps1_mmce_fs_result_t result = fs_validate_file_transfer(handle, false, PS1_MMCE_FS_MAX_READ_TRANSFER);
    bool complete = result != PS1_MMCE_FS_RESULT_OK;
    if (complete) {
        fs_op_data.result = result;
    } else if (fs_op_data.bytes_read >= fs_op_data.length) {
        fs_op_data.result = PS1_MMCE_FS_RESULT_OK;
        complete = true;
    } else {
        fs_record_read_origin(handle);
        uint8_t head = fs_op_data.head_idx;
        if (__atomic_load_n(&fs_op_data.buffer_state[head], __ATOMIC_ACQUIRE) == PS1_MMCE_FS_BUFFER_NOT_READY) {
            complete = fs_fill_read_buffer(handle, head);
        }
    }
    return complete;
}

/* Write: buffer 0 holds the block from Core 1. A zero block length only
   validates the handle and access rights (first poll of a write stream). */
static void fs_write_file(void) {
    fs_handle_t* handle = fs_find_delivered_handle(fs_op_data.handle, FS_HANDLE_FILE);
    uint16_t block_length = fs_op_data.buffer_length[0];
    fs_op_data.bytes_written = 0U;
    ps1_mmce_fs_result_t result = fs_validate_file_transfer(handle, true, PS1_MMCE_FS_MAX_TRANSFER);
    if (result == PS1_MMCE_FS_RESULT_OK && block_length > PS1_MMCE_FS_BLOCK_SIZE) {
        result = PS1_MMCE_FS_RESULT_RANGE;
    }
    if (result == PS1_MMCE_FS_RESULT_OK && block_length != 0U) {
        uint32_t written_bytes = 0U;
        int write_error = fs_io_write(handle, (const void*)fs_op_data.buffer[0], block_length, &written_bytes);
        fs_op_data.bytes_written = written_bytes;
        result = !write_error && written_bytes == block_length ? PS1_MMCE_FS_RESULT_OK : PS1_MMCE_FS_RESULT_IO_ERROR;
    }
    fs_op_data.result = result;
}

static ps1_mmce_fs_result_t fs_get_seek_base(fs_handle_t* handle, uint64_t* base) {
    ps1_mmce_fs_result_t result = PS1_MMCE_FS_RESULT_OK;
    switch (fs_op_data.whence) {
        case SEEK_SET: *base = 0U; break;
        case SEEK_CUR: *base = fs_io_tell(handle); break;
        case SEEK_END: *base = fs_io_size(handle); break;
        default: result = PS1_MMCE_FS_RESULT_INVALID; break;
    }
    return result;
}

static ps1_mmce_fs_result_t fs_resolve_seek_target(fs_handle_t* handle, uint64_t* target) {
    ps1_mmce_fs_result_t result = PS1_MMCE_FS_RESULT_BAD_HANDLE;
    if (handle != NULL) {
        uint64_t base = 0U;
        result = fs_get_seek_base(handle, &base);
        if (result == PS1_MMCE_FS_RESULT_OK
            && !ps1_mmce_fs_seek_target(base, fs_op_data.offset, target)) {
            result = PS1_MMCE_FS_RESULT_RANGE;
        }
    }
    return result;
}

/* Publish the position only after storage confirms the seek. */
static ps1_mmce_fs_result_t fs_seek_to_target(fs_handle_t* handle, uint64_t target) {
    ps1_mmce_fs_result_t result = PS1_MMCE_FS_RESULT_IO_ERROR;
    if (fs_io_seek(handle, target) == 0) {
        fs_op_data.position = target;
        result = PS1_MMCE_FS_RESULT_OK;
    }
    return result;
}

static void fs_seek_file(void) {
    fs_handle_t* handle = fs_find_delivered_handle(fs_op_data.handle, FS_HANDLE_FILE);
    uint64_t target = 0U;
    fs_op_data.position = 0U;

    ps1_mmce_fs_result_t result = fs_resolve_seek_target(handle, &target);
    if (result == PS1_MMCE_FS_RESULT_OK) {
        result = fs_seek_to_target(handle, target);
    }
    fs_op_data.result = result;
}

static ps1_mmce_fs_result_t fs_validate_existing_path(char* physical, size_t capacity, bool reject_open) {
    ps1_mmce_fs_result_t result = PS1_MMCE_FS_RESULT_OK;
    if (!fs_build_path((const char*)fs_op_data.path[0], physical, capacity)) {
        result = PS1_MMCE_FS_RESULT_NAME_TOO_LONG;
    } else if (!sd_exists(physical)) {
        result = PS1_MMCE_FS_RESULT_NOT_FOUND;
    } else if (reject_open && fs_path_is_open(physical)) {
        result = PS1_MMCE_FS_RESULT_ACCESS;
    }
    return result;
}

/* Releases the temporary descriptor before the caller mutates the path. */
static ps1_mmce_fs_result_t fs_check_path_type(const char* physical, bool expect_directory) {
    int descriptor = sd_open(physical, O_RDONLY);
    ps1_mmce_fs_result_t result = PS1_MMCE_FS_RESULT_IO_ERROR;
    if (descriptor >= 0) {
        result = sd_is_dir(descriptor) == expect_directory ? PS1_MMCE_FS_RESULT_OK : PS1_MMCE_FS_RESULT_INVALID;
        sd_close(descriptor);
    }
    return result;
}

static void fs_remove_file(void) {
    char physical[PS1_MMCE_FS_PHYSICAL_PATH_MAX];
    ps1_mmce_fs_result_t result = fs_validate_existing_path(physical, sizeof(physical), true);
    if (result == PS1_MMCE_FS_RESULT_OK) {
        result = fs_check_path_type(physical, false);
    }
    if (result == PS1_MMCE_FS_RESULT_OK) {
        result = sd_remove(physical) == 0 ? PS1_MMCE_FS_RESULT_OK : PS1_MMCE_FS_RESULT_IO_ERROR;
    }
    fs_op_data.result = result;
}

static void fs_create_directory(void) {
    char physical[PS1_MMCE_FS_PHYSICAL_PATH_MAX];
    ps1_mmce_fs_result_t result = PS1_MMCE_FS_RESULT_OK;
    if (!fs_build_path((const char*)fs_op_data.path[0], physical, sizeof(physical))) {
        result = PS1_MMCE_FS_RESULT_NAME_TOO_LONG;
    } else if (sd_exists(physical)) {
        result = PS1_MMCE_FS_RESULT_EXISTS;
    } else if (fs_parent_missing(physical)) {
        result = PS1_MMCE_FS_RESULT_NOT_FOUND;
    } else {
        result = sd_mkdir(physical) == 0 ? PS1_MMCE_FS_RESULT_OK : PS1_MMCE_FS_RESULT_IO_ERROR;
    }
    fs_op_data.result = result;
}

static ps1_mmce_fs_result_t fs_directory_iteration_error(int iterate_result) {
    ps1_mmce_fs_result_t result = iterate_result == -2 ? PS1_MMCE_FS_RESULT_NO_HANDLES : PS1_MMCE_FS_RESULT_IO_ERROR;
    return result;
}

static bool fs_is_dot_entry(const char* name) {
    bool is_dot = strcmp(name, ".") == 0 || strcmp(name, "..") == 0;
    return is_dot;
}

static ps1_mmce_fs_result_t fs_check_directory_empty(int directory_fd) {
    bool complete = false;
    ps1_mmce_fs_result_t result = PS1_MMCE_FS_RESULT_OK;
    while (!complete) {
        int entry_fd = -1;
        int iterate_result = sd_iterate_dir_checked(directory_fd, &entry_fd);
        complete = iterate_result != 1;
        if (iterate_result == 1) {
            char entry_name[4] = {0};
            sd_get_name(entry_fd, entry_name, sizeof(entry_name));
            bool is_dot = fs_is_dot_entry(entry_name);
            sd_close(entry_fd);
            if (!is_dot) {
                result = PS1_MMCE_FS_RESULT_NOT_EMPTY;
                complete = true;
            }
        } else if (iterate_result < 0) {
            result = fs_directory_iteration_error(iterate_result);
        }
    }
    return result;
}

static void fs_remove_directory(void) {
    char physical[PS1_MMCE_FS_PHYSICAL_PATH_MAX];
    int directory_fd = -1;
    ps1_mmce_fs_result_t result = fs_validate_existing_path(physical, sizeof(physical), true);
    if (result == PS1_MMCE_FS_RESULT_OK) {
        directory_fd = sd_open(physical, O_RDONLY);
        if (directory_fd < 0) {
            result = PS1_MMCE_FS_RESULT_IO_ERROR;
        } else if (!sd_is_dir(directory_fd)) {
            result = PS1_MMCE_FS_RESULT_INVALID;
        } else {
            result = fs_check_directory_empty(directory_fd);
        }
    }
    if (directory_fd >= 0) {
        sd_close(directory_fd);
    }
    if (result == PS1_MMCE_FS_RESULT_OK) {
        result = sd_rmdir(physical) == 0 ? PS1_MMCE_FS_RESULT_OK : PS1_MMCE_FS_RESULT_IO_ERROR;
    }
    fs_op_data.result = result;
}

static void fs_rename(void) {
    char source[PS1_MMCE_FS_PHYSICAL_PATH_MAX];
    char destination[PS1_MMCE_FS_PHYSICAL_PATH_MAX];
    ps1_mmce_fs_result_t result = PS1_MMCE_FS_RESULT_OK;
    if (!fs_build_path((const char*)fs_op_data.path[0], source, sizeof(source)) ||
        !fs_build_path((const char*)fs_op_data.path[1], destination, sizeof(destination))) {
        result = PS1_MMCE_FS_RESULT_NAME_TOO_LONG;
    } else if (!sd_exists(source)) {
        result = PS1_MMCE_FS_RESULT_NOT_FOUND;
    } else if (sd_exists(destination)) {
        result = PS1_MMCE_FS_RESULT_EXISTS;
    } else if (fs_parent_missing(destination)) {
        result = PS1_MMCE_FS_RESULT_NOT_FOUND;
    } else if (fs_path_is_open(source) || fs_path_is_open(destination)) {
        result = PS1_MMCE_FS_RESULT_ACCESS;
    } else {
        result = sd_rename(source, destination) == 0 ? PS1_MMCE_FS_RESULT_OK : PS1_MMCE_FS_RESULT_IO_ERROR;
    }
    fs_op_data.result = result;
}

static void fs_open_directory(void) {
    char physical[PS1_MMCE_FS_PHYSICAL_PATH_MAX];
    fs_op_data.handle = 0xFFU;
    ps1_mmce_fs_result_t result = fs_validate_existing_path(physical, sizeof(physical), false);
    if (result == PS1_MMCE_FS_RESULT_OK) {
        fs_close_undelivered_handles();
        result = fs_open_handle(physical, FS_HANDLE_DIRECTORY, 0U);
    }
    fs_op_data.result = result;
}

static ps1_mmce_fs_result_t fs_read_directory_entry(int entry_fd, bool* is_dot) {
    memset((void*)fs_op_data.name, 0, sizeof(fs_op_data.name));
    size_t name_length = sd_get_name(entry_fd, (void*)fs_op_data.name, sizeof(fs_op_data.name));
    *is_dot = fs_is_dot_entry((const char*)fs_op_data.name);
    ps1_mmce_fs_result_t result = PS1_MMCE_FS_RESULT_OK;
    if (!*is_dot) {
        if (name_length == 0U || name_length + 1U > PS1_MMCE_FS_MAX_PATH) {
            result = name_length ? PS1_MMCE_FS_RESULT_NAME_TOO_LONG : PS1_MMCE_FS_RESULT_IO_ERROR;
        } else {
            fs_op_data.entry_type = sd_is_dir(entry_fd) ? 0x01U : 0x00U;
            fs_op_data.entry_size = fs_op_data.entry_type == 0x01U ? 0U : sd_filesize64(entry_fd);
            fs_op_data.name_length = (uint16_t)(name_length + 1U);
        }
    }
    return result;
}

static ps1_mmce_fs_result_t fs_find_next_directory_entry(fs_handle_t* handle) {
    bool complete = false;
    ps1_mmce_fs_result_t result = PS1_MMCE_FS_RESULT_OK;
    while (!complete) {
        int entry_fd = -1;
        int iterate_result = sd_iterate_dir_checked(handle->fd, &entry_fd);
        if (iterate_result < 0) {
            result = fs_directory_iteration_error(iterate_result);
            complete = true;
        } else if (iterate_result == 0) {
            handle->directory_eof = true;
            result = PS1_MMCE_FS_RESULT_EOF;
            complete = true;
        } else {
            bool is_dot = false;
            result = fs_read_directory_entry(entry_fd, &is_dot);
            sd_close(entry_fd);
            complete = !is_dot;
        }
    }
    return result;
}

static void fs_read_directory(void) {
    fs_handle_t* handle = fs_find_delivered_handle(fs_op_data.handle, FS_HANDLE_DIRECTORY);
    ps1_mmce_fs_result_t result = PS1_MMCE_FS_RESULT_BAD_HANDLE;
    fs_op_data.name_length = 0U;
    if (handle != NULL) {
        result = handle->directory_eof ? PS1_MMCE_FS_RESULT_EOF : fs_find_next_directory_entry(handle);
    }
    fs_op_data.result = result;
}

static void fs_close_directory(void) {
    fs_close_delivered_handle(FS_HANDLE_DIRECTORY);
}

/* Explicit abort/lifecycle boundaries reclaim orphan handles and rewind reads.
   Ordinary /CS rises between staged transfers do not request cancellation. */
static void fs_process_abort(void) {
    if (__atomic_load_n(&fs_read_origin_valid, __ATOMIC_ACQUIRE)) {
        fs_handle_t* handle = fs_find_delivered_handle(fs_read_origin_handle, FS_HANDLE_FILE);
        if (handle != NULL) {
            sd_seek64(handle->fd, (int64_t)fs_read_origin, SEEK_SET);
        }
        __atomic_store_n(&fs_read_origin_valid, false, __ATOMIC_RELEASE);
    }
    fs_close_undelivered_handles();

    fs_disc_stream_started = false;
    if (!ps1_mmce_fs_idle()) {
        fs_clear_buffer_states();
        fs_op_data.result = PS1_MMCE_FS_RESULT_INTERNAL;
        atomic_store_explicit(&fs_operation, PS1_MMCE_FS_OP_NONE, memory_order_release);
    }
    __atomic_store_n(&fs_abort_in_progress, false, __ATOMIC_RELEASE);
}

/* Fill free ring entries during this task slice without waiting for Core 1. */
static bool fs_fill_read_ring(void) {
    bool complete = false;
    for (unsigned blocks_filled = 0U; blocks_filled < PS1_MMCE_FS_BUFFER_COUNT; ++blocks_filled) {
        if (__atomic_load_n(&fs_abort_request, __ATOMIC_ACQUIRE)) {
            break;
        }
        complete = fs_read_next_block();
        if (complete) {
            break;
        }
        if (__atomic_load_n(&fs_op_data.buffer_state[fs_op_data.head_idx], __ATOMIC_ACQUIRE) != PS1_MMCE_FS_BUFFER_NOT_READY) {
            break;
        }
    }
    return complete;
}

/* READ_AT miss: the ring restarts empty at the requested offset. */
static void fs_read_at_reposition(void) {
    fs_handle_t* handle = fs_find_delivered_handle(fs_op_data.handle, FS_HANDLE_FILE);
    ps1_mmce_fs_result_t result = PS1_MMCE_FS_RESULT_OK;
    fs_ra_drop();
    if (handle == NULL) {
        result = PS1_MMCE_FS_RESULT_BAD_HANDLE;
    } else if (!handle->readable) {
        result = PS1_MMCE_FS_RESULT_ACCESS;
    } else if (fs_op_data.offset < 0 || fs_op_data.offset > (int64_t)UINT32_MAX) {
        result = PS1_MMCE_FS_RESULT_RANGE;
    } else if (fs_io_seek(handle, (uint64_t)fs_op_data.offset) != 0) {
        result = PS1_MMCE_FS_RESULT_IO_ERROR;
    } else {
        fs_ra.start = (uint32_t)fs_op_data.offset;
        fs_ra.end = (uint32_t)fs_op_data.offset;
        fs_ra.state = PS1_MMCE_FS_RA_FILL;
        __atomic_store_n(&fs_ra.handle, fs_op_data.handle, __ATOMIC_RELEASE);
    }
    fs_op_data.result = result;
}

/* Background read-ahead while no operation runs: one SD read of at most
   FS_RA_CHUNK bytes into the free part of the ring per task slice. */
static void fs_ra_task(void) {
    __atomic_store_n(&fs_ra.busy, true, __ATOMIC_SEQ_CST);
    if (__atomic_load_n(&fs_ra.kill, __ATOMIC_SEQ_CST)) {
        fs_ra_drop();
    } else if (fs_ra.handle != 0U && fs_ra.state == PS1_MMCE_FS_RA_FILL) {
        fs_handle_t* handle = fs_find_delivered_handle(fs_ra.handle, FS_HANDLE_FILE);
        uint32_t end = fs_ra.end;
        uint32_t free_bytes = FS_RA_SIZE - (end - __atomic_load_n(&fs_ra.start, __ATOMIC_ACQUIRE));
        uint32_t position = end & fs_ra.mask;
        uint32_t chunk = FS_RA_SIZE - position;   /* contiguous up to the wrap */
        if (chunk > free_bytes) chunk = free_bytes;
        if (chunk > FS_RA_CHUNK) chunk = FS_RA_CHUNK;
        if (handle == NULL) {
            fs_ra_drop();
        } else if (chunk >= FS_RA_CHUNK || (chunk && chunk == FS_RA_SIZE - position)) {
            int got = fs_io_read(handle, fs_ra.buffer + position, chunk);
            if (got < 0) {
                fs_ra.state = PS1_MMCE_FS_RA_ERROR;
            } else {
                __atomic_store_n(&fs_ra.end, end + (uint32_t)got, __ATOMIC_RELEASE);
                if ((uint32_t)got < chunk) {
                    fs_ra.state = PS1_MMCE_FS_RA_EOF;
                }
            }
        }
    }
    __atomic_store_n(&fs_ra.busy, false, __ATOMIC_SEQ_CST);
}

static bool fs_execute_operation(uint32_t operation) {
    bool complete = true;
    switch (operation) {
        case PS1_MMCE_FS_OP_OPEN_FILE: fs_open_file(); break;
        case PS1_MMCE_FS_OP_CLOSE_FILE: fs_close_file(); break;
        case PS1_MMCE_FS_OP_READ: complete = fs_fill_read_ring(); break;
        case PS1_MMCE_FS_OP_WRITE: fs_write_file(); break;
        case PS1_MMCE_FS_OP_SEEK_FILE: fs_seek_file(); break;
        case PS1_MMCE_FS_OP_REMOVE_FILE: fs_remove_file(); break;
        case PS1_MMCE_FS_OP_CREATE_DIR: fs_create_directory(); break;
        case PS1_MMCE_FS_OP_REMOVE_DIR: fs_remove_directory(); break;
        case PS1_MMCE_FS_OP_RENAME: fs_rename(); break;
        case PS1_MMCE_FS_OP_OPEN_DIR: fs_open_directory(); break;
        case PS1_MMCE_FS_OP_READ_DIR: fs_read_directory(); break;
        case PS1_MMCE_FS_OP_CLOSE_DIR: fs_close_directory(); break;
        case PS1_MMCE_FS_OP_OPEN_DISC: fs_open_disc(); break;
        case PS1_MMCE_FS_OP_CLOSE_DISC: fs_close_disc(); break;
        case PS1_MMCE_FS_OP_READ_SECTORS: complete = fs_fill_sector_ring(); break;
        case PS1_MMCE_FS_OP_READ_AT: fs_read_at_reposition(); break;
        case PS1_MMCE_FS_OP_OPEN_BLOB: fs_open_blob(); break;
        case PS1_MMCE_FS_OP_CLOSE_ALL: fs_close_all(); break;
        case PS1_MMCE_FS_OP_SET_OVERLAY: fs_set_overlay(); break;
        case PS1_MMCE_FS_OP_CHANGE_DISC: fs_change_disc(); break;
        default: complete = false; break;
    }
    return complete;
}

void ps1_mmce_fs_run(void) {
    bool aborted = __atomic_exchange_n(&fs_abort_request, false, __ATOMIC_ACQ_REL);
    uint32_t operation = atomic_load_explicit(&fs_operation, memory_order_acquire);
    if (aborted) {
        fs_ra_drop();
        fs_process_abort();
    } else if (operation != PS1_MMCE_FS_OP_NONE) {
        if (fs_execute_operation(operation)) {
            atomic_store_explicit(&fs_operation, PS1_MMCE_FS_OP_NONE, memory_order_release);
        }
    } else {
        if (fs_ra.handle != 0U || __atomic_load_n(&fs_ra.kill, __ATOMIC_SEQ_CST)) {
            fs_ra_task();
        }
        /* Sectors for READ_SECTORS_BURST: until all are there or Core 1 wants something. */
        while (ps1_mmce_fs_idle() && !__atomic_load_n(&fs_abort_request, __ATOMIC_ACQUIRE) && ps1_mmce_fs_disc_burst_task()) {}
    }
}

bool ps1_mmce_fs_idle(void) {
    return atomic_load_explicit(&fs_operation, memory_order_acquire) == PS1_MMCE_FS_OP_NONE;
}

bool ps1_mmce_fs_can_switch_card(void) {
    uint32_t operation = atomic_load_explicit(&fs_operation, memory_order_acquire);
    return operation == PS1_MMCE_FS_OP_NONE ||
           operation == PS1_MMCE_FS_OP_READ || operation == PS1_MMCE_FS_OP_READ_SECTORS;
}

static void fs_reset_operation_state(void) {
    __atomic_store_n(&fs_abort_request, false, __ATOMIC_RELEASE);
    __atomic_store_n(&fs_abort_in_progress, false, __ATOMIC_RELEASE);
    __atomic_store_n(&fs_read_origin_valid, false, __ATOMIC_RELEASE);
    atomic_store_explicit(&fs_operation, PS1_MMCE_FS_OP_NONE, memory_order_release);
}

void ps1_mmce_fs_init(void) {
    if (fs_initialized) {
        fs_close_all_handles();
    } else if (!ps1_mmce_fs_crit.spin_lock) {
        /* Only short, non-nested buffer-state accesses hold this lock. Use a
           shared SDK stripe: both modes plus TinyUSB exhaust the eight
           exclusively claimable RP2040 spinlocks otherwise. */
        critical_section_init_with_lock_num(&ps1_mmce_fs_crit, next_striped_spin_lock_num());
    }

    memset((void*)&fs_op_data, 0, sizeof(fs_op_data));
    for (uint8_t i = 0U; i < PS1_MMCE_FS_MAX_HANDLES; ++i) {
        fs_invalidate_handle(&fs_handles[i]);
    }
    for (uint8_t i = 0U; i < PS1_MMCE_FS_MAX_VIEWS; ++i) {
        fs_invalidate_handle(&fs_views[i]);
    }

    fs_reset_operation_state();
    if (!fs_initialized) {
        ps1_mmce_fs_disc_init();
    }
    fs_disc_stream_started = false;
    fs_ra_setup();

    fs_root_ready = sd_exists("/") != 0;
    fs_initialized = true;
}

/* Ends the operation core 1 abandoned. A complete write block may have
   arrived between the switch check and the worker's exit acknowledgement:
   commit it. An interrupted read rewinds, as on an explicit abort. */
static void fs_end_abandoned_operation(void) {
    if (atomic_load_explicit(&fs_operation, memory_order_acquire) == PS1_MMCE_FS_OP_WRITE &&
        fs_op_data.buffer_length[0] != 0U) {
        fs_write_file();
    }
    fs_process_abort();
    fs_ra_setup();
    memset((void*)&fs_op_data, 0, sizeof(fs_op_data));
    fs_reset_operation_state();
}

void ps1_mmce_fs_card_switch(void) {
    fs_end_abandoned_operation();
}

void ps1_mmce_fs_reset(void) {
    fs_end_abandoned_operation();
    fs_close_all_handles();
    fs_initialized = false;
}

// Core 1
bool ps1_mmce_fs_is_ready(void) {
    return !__atomic_load_n(&fs_abort_in_progress, __ATOMIC_ACQUIRE) && ps1_mmce_fs_idle();
}

void ps1_mmce_fs_signal_operation(int op) {
    __atomic_store_n(&fs_read_origin_valid, false, __ATOMIC_RELEASE);
    atomic_store_explicit(&fs_operation, (uint32_t)op, memory_order_release);
}

void __time_critical_func(ps1_mmce_fs_abort)(void) {
    __atomic_store_n(&fs_abort_in_progress, true, __ATOMIC_RELEASE);
    __atomic_store_n(&fs_abort_request, true, __ATOMIC_RELEASE);
}

void __time_critical_func(ps1_mmce_fs_finish_read)(void) {
    __atomic_store_n(&fs_read_origin_valid, false, __ATOMIC_RELEASE);
}

void ps1_mmce_fs_mark_handle_delivered(uint8_t public_handle) {
    fs_handle_t* handle = fs_slot_of(public_handle);
    if (handle != NULL) {
        if (handle->used) {
            __atomic_store_n(&handle->delivered, true, __ATOMIC_RELEASE);
        }
    }
}

ps1_mmce_fs_ra_t* ps1_mmce_fs_get_ra(void) {
    return &fs_ra;
}

/* Drops the ring before an operation that uses the op_data buffers or a file
   position. Core 0 checks kill after raising busy, before it writes ring
   memory, so once kill is set and busy is seen low it writes no more; it
   clears the ring itself on its next slice. Waits at most for one ring SD
   read (FS_RA_CHUNK bytes). */
bool __time_critical_func(ps1_mmce_fs_ra_quiesce)(void) {
    __atomic_store_n(&fs_ra.kill, true, __ATOMIC_SEQ_CST);
    uint64_t deadline = time_us_64() + 2000U;
    while (__atomic_load_n(&fs_ra.busy, __ATOMIC_SEQ_CST)) {
        if (time_us_64() > deadline) {
            return false;
        }
    }
    return true;
}

ps1_mmce_fs_op_data_t* ps1_mmce_fs_get_op_data(void) {
    return (ps1_mmce_fs_op_data_t*)&fs_op_data;
}
