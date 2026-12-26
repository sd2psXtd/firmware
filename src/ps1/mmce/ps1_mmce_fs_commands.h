#pragma once

#include <stdint.h>

/* MMCE memory-card command 0x28 subcommands. Core 1 decodes parameters and resumes the active command on POLL while
   ps1_mmce_fs.c owns the corresponding filesystem operation on Core 0. */
typedef enum {
    PS1_MMCE_FS_CMD_GET_CAPABILITIES = 0x00,
    PS1_MMCE_FS_CMD_OPEN_FILE = 0x01,
    PS1_MMCE_FS_CMD_CLOSE_FILE = 0x02,
    PS1_MMCE_FS_CMD_READ_FILE = 0x03,
    PS1_MMCE_FS_CMD_WRITE_FILE = 0x04,
    PS1_MMCE_FS_CMD_SEEK_FILE = 0x05,
    PS1_MMCE_FS_CMD_REMOVE_FILE = 0x06,
    PS1_MMCE_FS_CMD_CREATE_DIR = 0x07,
    PS1_MMCE_FS_CMD_REMOVE_DIR = 0x08,
    PS1_MMCE_FS_CMD_RENAME = 0x09,
    PS1_MMCE_FS_CMD_OPEN_DIR = 0x0A,
    PS1_MMCE_FS_CMD_READ_DIR = 0x0B,
    PS1_MMCE_FS_CMD_CLOSE_DIR = 0x0C,
    /* Resumes a staged command that answered BUSY in a previous transfer. */
    PS1_MMCE_FS_CMD_POLL = 0x0D,
    PS1_MMCE_FS_CMD_ABORT = 0x0E,
    /* Reserved byte, framed as CLOSE_FILE: closes every file, directory and
       disc handle, e.g. those a crashed client left open. Older firmware
       answers the reserved header byte with 0xFF (unknown command). */
    PS1_MMCE_FS_CMD_CLOSE_ALL = 0x0F,
    /* Disc image commands, experimental (ps1-mmce/doc/ps1-mmce-disc.md). */
    PS1_MMCE_FS_CMD_OPEN_DISC = 0x10,
    PS1_MMCE_FS_CMD_GET_TOC = 0x11,
    PS1_MMCE_FS_CMD_READ_SECTORS = 0x12,
    PS1_MMCE_FS_CMD_CLOSE_DISC = 0x13,
    /* handle, offset:u32, block_count:u16, final_length:u16 (as READ_FILE).
       Positionless read through the device's read-ahead ring: if the ring
       already holds the offset, the READ_FILE block stream starts in this
       transfer (first status BLOCK_READY); otherwise BUSY and the stream
       follows on POLL. The handle's file position is unspecified afterwards
       (any other command drops the ring). Older firmware answers the
       reserved header byte with 0xFF (unknown command). */
    PS1_MMCE_FS_CMD_READ_AT = 0x14,
    /* Subchannel Q overrides of the mounted disc (ps1-mmce/doc/ps1-mmce-disc.md). */
    PS1_MMCE_FS_CMD_GET_SUBQ = 0x15,
    /* disc handle, tag[4], access: a view on a blob of the mounted image
       (ps1-mmce/doc/ps1-mmce-image.md), answered with a handle frame. */
    PS1_MMCE_FS_CMD_OPEN_DISC_BLOB = 0x16,
    PS1_MMCE_FS_CMD_GET_SUBQ_AT = 0x17,
    /* Sectors of the mounted disc without a per-byte /ACK, checksummed
       (doc/ps1-mmce-burst.md). Unknown to a backend that cannot send bursts. */
    PS1_MMCE_FS_CMD_READ_SECTORS_BURST = 0x18,
#define PS1_MMCE_FS_BURST_ZEROS 4U /* bit in its format: the client takes "the rest of the sector is zero" */
    /* disc handle, tag[4], guard:u32: replace sectors of the mounted disc by
       those of a blob (ps1-mmce/doc/ps1-mmce-disc.md). */
    PS1_MMCE_FS_CMD_SET_DISC_OVERLAY = 0x19,
    /* READ_SECTORS_BURST with one parameter instead of eleven bytes. */
    PS1_MMCE_FS_CMD_READ_NEXT_BURST = 0x1A,
    /* disc handle, number: another image of the playlist behind the same
       handle (ps1-mmce/doc/ps1-mmce-disc.md). */
    PS1_MMCE_FS_CMD_CHANGE_DISC = 0x1B,
} ps1_mmce_fs_command_t;

/* Core 1 entry point for memory-card command 0x28. */
void ps1_mmce_fs_command(void);

/* Value of the reserved header byte (after the subcommand) by which a client
 * that already switched to a fast SIO rate asks for the short ACK delay for
 * the rest of this selection. Any other value (0x00 so far) keeps the stock
 * delay. */
#define PS1_MMCE_FS_FAST_ACK_REQUEST 0xA5U

/* Discards the staged session and requests an underlying Core 0 abort. This
   is for actual memory-card core exit/remount boundaries, not ordinary /CS
   rises between params and FS_POLL transfers. */
void ps1_mmce_fs_commands_abort(void);
