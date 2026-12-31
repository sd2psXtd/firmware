#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "pico/critical_section.h"

#define PS1_MMCE_FS_BLOCK_SIZE        256U
#define PS1_MMCE_FS_PROTOCOL_VERSION  0x0100U
#define PS1_MMCE_FS_BUFFER_COUNT      16U
#define PS1_MMCE_FS_MAX_READ_BLOCKS   4096U
#define PS1_MMCE_FS_MAX_READ_TRANSFER (PS1_MMCE_FS_BLOCK_SIZE * PS1_MMCE_FS_MAX_READ_BLOCKS)
#define PS1_MMCE_FS_MAX_TRANSFER      4096U /* WRITE_FILE maximum */
#define PS1_MMCE_FS_MAX_PATH          240U
#define PS1_MMCE_FS_MAX_HANDLES       4U
/* Blob views of the mounted image (OPEN_DISC_BLOB): public ids 0x11..0x14,
   outside the file handle range, not counted in max_handles. */
#define PS1_MMCE_FS_MAX_VIEWS         4U
#define PS1_MMCE_FS_FIRST_VIEW        0x11U
/* Full FAT/exFAT UTF-8 name scratch space, before enforcing MAX_PATH. */
#define PS1_MMCE_FS_NATIVE_NAME_MAX 768U

#define PS1_MMCE_FS_BUFFER_NOT_READY 0x0U
#define PS1_MMCE_FS_BUFFER_READY     0x1U
#define PS1_MMCE_FS_BUFFER_INVALID   0x2U

typedef enum {
    PS1_MMCE_FS_RESULT_OK = 0x00,
    PS1_MMCE_FS_RESULT_EOF = 0x01,
    PS1_MMCE_FS_RESULT_UNSUPPORTED = 0x02,
    PS1_MMCE_FS_RESULT_INVALID = 0x03,
    PS1_MMCE_FS_RESULT_BAD_HANDLE = 0x04,
    PS1_MMCE_FS_RESULT_ACCESS = 0x05,
    PS1_MMCE_FS_RESULT_NOT_FOUND = 0x06,
    PS1_MMCE_FS_RESULT_EXISTS = 0x07,
    PS1_MMCE_FS_RESULT_NO_SPACE = 0x08,
    PS1_MMCE_FS_RESULT_IO_ERROR = 0x09,
    PS1_MMCE_FS_RESULT_NAME_TOO_LONG = 0x0A,
    PS1_MMCE_FS_RESULT_BAD_CRC = 0x0B,
    PS1_MMCE_FS_RESULT_NO_HANDLES = 0x0C,
    PS1_MMCE_FS_RESULT_NOT_EMPTY = 0x0D,
    PS1_MMCE_FS_RESULT_RANGE = 0x0E,
    PS1_MMCE_FS_RESULT_INTERNAL = 0xFF,
} ps1_mmce_fs_result_t;

typedef enum {
    PS1_MMCE_FS_OP_NONE = 0x0,
    PS1_MMCE_FS_OP_OPEN_FILE = 0x1,
    PS1_MMCE_FS_OP_CLOSE_FILE = 0x2,
    PS1_MMCE_FS_OP_READ = 0x3,
    PS1_MMCE_FS_OP_WRITE = 0x4,
    PS1_MMCE_FS_OP_SEEK_FILE = 0x5,
    PS1_MMCE_FS_OP_REMOVE_FILE = 0x7,
    PS1_MMCE_FS_OP_CREATE_DIR = 0x8,
    PS1_MMCE_FS_OP_REMOVE_DIR = 0x9,
    PS1_MMCE_FS_OP_RENAME = 0xA,
    PS1_MMCE_FS_OP_OPEN_DIR = 0xB,
    PS1_MMCE_FS_OP_READ_DIR = 0xC,
    PS1_MMCE_FS_OP_CLOSE_DIR = 0xD,
    /* Disc image commands, experimental (ps1-mmce/doc/ps1-mmce-disc.md). */
    PS1_MMCE_FS_OP_OPEN_DISC = 0xE,
    PS1_MMCE_FS_OP_CLOSE_DISC = 0xF,
    PS1_MMCE_FS_OP_READ_SECTORS = 0x10,
    /* READ_AT miss: reposition the read-ahead ring (see ps1_mmce_fs_ra_t). */
    PS1_MMCE_FS_OP_READ_AT = 0x11,
    /* Blob view of the mounted image (ps1-mmce/doc/ps1-mmce-image.md). */
    PS1_MMCE_FS_OP_OPEN_BLOB = 0x12,
    PS1_MMCE_FS_OP_CLOSE_ALL = 0x13,
    PS1_MMCE_FS_OP_SET_OVERLAY = 0x14,
    PS1_MMCE_FS_OP_CHANGE_DISC = 0x15,
} ps1_mmce_fs_operation_t;

/* READ_AT read-ahead ring. One file range [start, end) of one public handle,
 * stored at file offset & mask. Single producer (Core 0, ps1_mmce_fs_run
 * while no operation runs) and single consumer (Core 1): Core 0 only writes
 * bytes at and after end and publishes end afterwards; Core 1 only reads
 * bytes in [start, end) and moves start forward. The ring uses memory that is
 * idle in PS1 mode, no allocation of its own:
 * - PSRAM builds: the PS2-only part of bigmem (16 KiB);
 * - other builds: the op_data transfer buffers (4 KiB), shared with every
 *   other operation; ps1_mmce_fs_ra_quiesce() drops the ring before one. */
#define PS1_MMCE_FS_RA_IDLE   0U   /* no ring (handle 0) */
#define PS1_MMCE_FS_RA_FILL   1U   /* filling / full */
#define PS1_MMCE_FS_RA_EOF    2U   /* end of file reached at end */
#define PS1_MMCE_FS_RA_ERROR  3U   /* read error at end */
typedef struct {
    uint8_t* buffer;
    uint32_t mask;              /* size - 1, size a power of two */
    volatile uint32_t start;    /* Core 1 */
    volatile uint32_t end;      /* Core 0 */
    volatile uint8_t handle;    /* public handle; Core 0 */
    volatile uint8_t state;     /* PS1_MMCE_FS_RA_*; Core 0 */
    volatile bool busy;         /* Core 0 is writing ring memory */
    volatile bool kill;         /* Core 1 asks Core 0 to drop the ring */
} ps1_mmce_fs_ra_t;

/* Shared parameter/result/data block. Core 1 writes the request fields while
   Core 0 is idle, then signals the operation; Core 0 executes the blocking SD
   I/O and stores results back. Buffer states are touched by both cores under
   ps1_mmce_fs_crit. */
typedef struct ps1_mmce_fs_op_data_t {
    int result; /* ps1_mmce_fs_result_t */

    uint8_t handle; /* in: public handle; out: published handle for opens */
    uint8_t flags;
    uint8_t whence;
    int64_t offset;
    uint32_t length; /* requested transfer length */

    uint32_t bytes_read;    /* Core 0 read progress */
    uint32_t bytes_written; /* Core 0 write progress */

    uint64_t position;

    uint8_t entry_type;
    uint64_t entry_size;
    uint16_t name_length;

    /* A request uses only one payload: paths, a directory entry name, or transfer blocks. */
    union {
        char path[2][PS1_MMCE_FS_MAX_PATH];
        char name[PS1_MMCE_FS_NATIVE_NAME_MAX];
        uint8_t buffer[PS1_MMCE_FS_BUFFER_COUNT][PS1_MMCE_FS_BLOCK_SIZE];
    };

    /* Core 0 fills the read ring at head_idx and Core 1 drains it at tail_idx.
       buffer_length[i] is the number of valid bytes in buffer[i]. */
    uint16_t buffer_length[PS1_MMCE_FS_BUFFER_COUNT];
    volatile uint8_t buffer_state[PS1_MMCE_FS_BUFFER_COUNT]; /* critical section */
    uint8_t head_idx;
    uint8_t tail_idx;
} ps1_mmce_fs_op_data_t;

extern critical_section_t ps1_mmce_fs_crit;

/* Flow (Core 1):
 * enter cmd handler function
 * ps1_mmce_fs_is_ready();                    core 1 must not signal while an
 *                                            operation is still running
 * write necessary data to ps1_mmce_fs_op_data_t
 * ps1_mmce_fs_signal_operation(op);          signal Core 0 to perform the op
 * respond BUSY and end the SIO transfer      Storage runs on Core 0; Core 1
 *                                            only performs bounded read lookahead
 * client re-issues 0x28 + FS_POLL until the op is ready or buffers are
 * available, then the result/data is streamed from RAM
 */

// Core 0
bool ps1_mmce_fs_idle(void);
/* Workers streaming reads can be cancelled once the transport has stopped. */
bool ps1_mmce_fs_can_switch_card(void);
void ps1_mmce_fs_init(void);
void ps1_mmce_fs_run(void);
/* Core 1 must have stopped publishing commands before either call. A card
   switch keeps the client's open files and mounted disc; reset (leaving PS1
   mode) closes them. Both drop work in flight and handles never delivered. */
void ps1_mmce_fs_card_switch(void);
void ps1_mmce_fs_reset(void);

// Core 1
bool ps1_mmce_fs_is_ready(void);
void ps1_mmce_fs_signal_operation(int op);
void ps1_mmce_fs_abort(void);
/* Complete delivery of a read before later aborts can rewind its origin. */
void ps1_mmce_fs_finish_read(void);
void ps1_mmce_fs_mark_handle_delivered(uint8_t handle);
ps1_mmce_fs_op_data_t* ps1_mmce_fs_get_op_data(void);
/* Core 1: the READ_AT ring, and dropping it before an operation that uses
   the op_data buffers or the file position (false: Core 0 still busy). */
ps1_mmce_fs_ra_t* ps1_mmce_fs_get_ra(void);
bool ps1_mmce_fs_ra_quiesce(void);
/* Core 1: true if the public handle is a delivered disc handle. */
bool ps1_mmce_fs_is_disc_handle(uint8_t handle);
