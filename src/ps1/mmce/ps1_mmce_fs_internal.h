#pragma once

/* Shared by the Core 0 side of PS1 MMCE FS, nobody else:
 *   ps1_mmce_fs.c          handles, files, directories, READ_AT ring, running the operations
 *   ps1_mmce_fs_views.c    blob views (OPEN_DISC_BLOB) and file I/O that knows about them
 *   ps1_mmce_fs_disc_ops.c operations on the mounted disc and its playlist
 *   ps1_mmce_fs_disc.c     the mounted image itself, ..._overlay.c and ..._burst.c what is on top of it
 * Everything here runs on Core 0 unless it says otherwise. */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "bigmem.h"
#include "ps1_mmce_fs.h"

#define PS1_FS_PATH_MAX 256U /* physical path with its NUL */

typedef enum {
    FS_HANDLE_NONE,
    FS_HANDLE_FILE,
    FS_HANDLE_DIRECTORY,
    FS_HANDLE_DISC, /* mounted disc image; fd unused (-1) */
} fs_handle_type_t;

/* How a view was opened (OPEN_DISC_BLOB, ps1-mmce/doc/ps1-mmce-image.md). */
enum { FS_VIEW_READ = 0U, FS_VIEW_REPLACE = 1U, FS_VIEW_UPDATE = 2U };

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
    uint8_t access; /* FS_VIEW_* */
    char tag[4];
    uint64_t base, size;
    bool sectors;    /* the SECT view */
    uint32_t window; /* SECT: added to its position (ps1_mmce_fs_disc_window) */
    char path[PS1_FS_PATH_MAX];
} fs_handle_t;

/* A run of sectors of SET_DISC_OVERLAY, as the blob has it (ps1_mmce_fs_overlay.c). */
typedef struct {
    uint32_t first; /* bits 0-23: LBA, 24-31: group */
    uint16_t count;
    uint16_t data;  /* first data sector, PS1_FS_OVERLAY_STORED: none */
} overlay_run_t;
#define PS1_FS_OVERLAY_RUNS_MAX 256U
#define PS1_FS_OVERLAY_STORED   0xFFFFU /* the image's own sectors */

/* The overlay that the client set on an image of the playlist; tag all zero: none. */
typedef struct {
    char tag[4];
    uint32_t guard;
} disc_overlay_t;
#define PS1_FS_DISCS_MAX 16U

/* Core 0 owns storage execution; Core 1 prepares requests and consumes results. */
typedef struct __attribute__((may_alias)) {
    volatile ps1_mmce_fs_op_data_t op;
    fs_handle_t handles[PS1_MMCE_FS_MAX_HANDLES];
    fs_handle_t views[PS1_MMCE_FS_MAX_VIEWS];
    overlay_run_t overlay_runs[PS1_FS_OVERLAY_RUNS_MAX];
    disc_overlay_t disc_overlays[PS1_FS_DISCS_MAX];
} ps1_fs_workspace_t;

#if WITH_PSRAM
/* PS1 mode uses only bigmem.ps1; the rest of the union (PS2 dirty tracking) is
 * idle until a switch to PS2 mode, which first resets this module. It is
 * initialised on every PS1 entry, and no handle survives a mode change:
 *   bigmem.ps1 | READ_AT ring | workspace | (free) | PS2 dirty bitmap */
#define PS1_FS_RA_OFFSET 4096U
#define PS1_FS_RA_SIZE   16384U
#define PS1_FS_WORK_OFFSET (PS1_FS_RA_OFFSET + PS1_FS_RA_SIZE)
#define PS1_FS_WORK (*(ps1_fs_workspace_t*)(void*)((uint8_t*)&bigmem + PS1_FS_WORK_OFFSET))
_Static_assert(sizeof(((bigmem_t*)0)->ps1) <= PS1_FS_RA_OFFSET, "READ_AT ring overlaps bigmem.ps1");
_Static_assert(PS1_FS_WORK_OFFSET + sizeof(ps1_fs_workspace_t) <= sizeof(((bigmem_t*)0)->ps2.dirty_heap),
               "PS1 workspace overlaps dirty bitmap");
#else
#define PS1_FS_RA_SIZE (PS1_MMCE_FS_BUFFER_COUNT * PS1_MMCE_FS_BLOCK_SIZE) /* the transfer buffers */
extern ps1_fs_workspace_t ps1_fs_workspace;
#define PS1_FS_WORK ps1_fs_workspace
#endif
_Static_assert((PS1_FS_RA_SIZE & (PS1_FS_RA_SIZE - 1U)) == 0U, "READ_AT ring size must be a power of two");
#define fs_op_data (PS1_FS_WORK.op)
#define fs_handles (PS1_FS_WORK.handles)
#define fs_views   (PS1_FS_WORK.views)

/* ---- ps1_mmce_fs.c ---- */
bool ps1_fs_root_ready(void);
bool ps1_fs_abort_requested(void);
bool ps1_fs_build_path(const char* relative, char* physical, size_t physical_size);
fs_handle_t* ps1_fs_find_delivered_handle(uint8_t public_handle, fs_handle_type_t type);
int ps1_fs_find_free_handle_slot(void);
/* The handle is in use from now on, but the client does not know it yet (delivered). */
void ps1_fs_publish_handle(int slot, int fd, fs_handle_type_t type, const char* path, uint8_t flags);
/* INTERNAL and the handle closed again if the client gave up meanwhile. */
ps1_mmce_fs_result_t ps1_fs_cancel_undelivered_open(int slot);
void ps1_fs_invalidate_handle(fs_handle_t* handle);
void ps1_fs_close_undelivered_handles(void);
/* One block of a read stream for Core 1; not a full one: the last. */
void ps1_fs_publish_read_buffer(uint8_t head, uint16_t bytes_read, bool full_block);
void ps1_fs_ra_drop(void);

/* ---- ps1_mmce_fs_views.c ---- */
void ps1_fs_open_blob(void);
/* discard: CLOSE_DISC or reset, nothing is committed. */
ps1_mmce_fs_result_t ps1_fs_close_view(fs_handle_t* view, bool discard);
void ps1_fs_close_views(bool undelivered_only);
/* CHANGE_DISC: a view stays while its file is another image's. */
void ps1_fs_close_view_files(void);
ps1_mmce_fs_result_t ps1_fs_reopen_views(void);
bool ps1_fs_writing_view_open(void);
/* File I/O of files and views; positions of a view count from its start. */
uint64_t ps1_fs_io_tell(fs_handle_t* handle);
uint64_t ps1_fs_io_size(fs_handle_t* handle);
int ps1_fs_io_seek(fs_handle_t* handle, uint64_t target);
int ps1_fs_io_read(fs_handle_t* handle, void* buffer, uint32_t count);
int ps1_fs_io_write(fs_handle_t* handle, const void* buffer, uint32_t count, uint32_t* written);

/* ---- ps1_mmce_fs_disc_ops.c: one function for each operation ---- */
void ps1_fs_open_disc(void);
void ps1_fs_change_disc(void);
void ps1_fs_set_overlay(void);
bool ps1_fs_fill_sector_ring(void); /* true: the stream is complete */
void ps1_fs_end_sector_stream(void);
