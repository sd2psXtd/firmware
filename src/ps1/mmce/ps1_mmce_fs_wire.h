#pragma once

/* Core 1 side of PS1 MMCE FS: the bytes of one selection and the session that a
 * command keeps between its transfers. Shared by ps1_mmce_fs_commands.c (files
 * and directories) and ps1_mmce_fs_disc_commands.c (disc images), nobody else.
 *
 * Everything that sends or receives returns false once the selection has ended;
 * the caller then returns without answering any further. */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "ps1_mmce_fs.h"
#include "ps1_mmce_fs_commands.h"

#define MMCE_FS_STREAM_BLOCK_READY 0x01U
#define MMCE_FS_STREAM_COMPLETE    0x02U
#define MMCE_FS_STREAM_ZEROS       0xACU /* bursts only; far from the others */
#define MMCE_FS_STATUS_BUSY        0xF0U
#define MMCE_FS_READ_LOOKAHEAD_US  1000U /* how long a stream waits for its next block before it ends the transfer */

typedef enum {
    FS_PHASE_PARAMETERS,
    FS_PHASE_POLL,
} fs_command_phase_t;

/* Core 1 returns BUSY while Core 0 executes storage operations. Reads may
   wait up to READ_LOOKAHEAD_US between blocks before ending the transfer. */
typedef enum {
    FS_STAGE_NONE = 0,
    FS_STAGE_RESULT,
    FS_STAGE_READ_BLOCK,
    FS_STAGE_READ_FOOTER,
    FS_STAGE_WRITE_BLOCK,
} fs_session_stage_t;

typedef struct {
    fs_session_stage_t stage;
    ps1_mmce_fs_command_t command;
    uint32_t bytes_transferred;
    uint32_t requested_bytes;
    uint16_t block_sequence;
    uint16_t pending_write_bytes;
    ps1_mmce_fs_result_t read_result;
} fs_session_t;

extern fs_session_t ps1_fs_session;

/* ---- bytes ---- */
bool ps1_fs_wire_respond(uint8_t response);                      /* queue one byte, do not wait for the client's */
bool ps1_fs_wire_exchange(uint8_t response, uint8_t* received);
bool ps1_fs_wire_receive(void* bytes, size_t length);            /* answered with 0x00 each */
bool ps1_fs_wire_send(const void* bytes, size_t length);         /* wait for the client's byte after each */
bool ps1_fs_wire_receive_number(uint32_t* value, unsigned bytes); /* big endian; untouched on false */
uint8_t* ps1_fs_wire_put(uint8_t* output, uint64_t value, unsigned bytes); /* big endian; returns the end */

/* ---- whole answers, including the closing 0xFF ---- */
void ps1_fs_send_busy(void);
void ps1_fs_send_frame(const void* bytes, size_t length);
void ps1_fs_send_result(ps1_mmce_fs_result_t result);
void ps1_fs_send_open_result(ps1_mmce_fs_result_t result, uint8_t handle);
void ps1_fs_send_stream_footer(ps1_mmce_fs_result_t result, uint32_t count);

/* ---- session ---- */
void ps1_fs_session_clear(void);
/* The cleared request block, or NULL while the session or Core 0 is busy. */
ps1_mmce_fs_op_data_t* ps1_fs_prepare_operation(void);
/* Hands the request to Core 0 and answers BUSY; the client continues with POLL. */
void ps1_fs_start_operation(ps1_mmce_fs_command_t command, fs_session_stage_t stage, ps1_mmce_fs_operation_t operation);
void ps1_fs_poll_open_result(void);
void ps1_fs_poll_status_result(void);
/* Path parameter: false if the selection ended. An invalid length omits the
   payload, including the second RENAME path. */
bool ps1_fs_receive_path(char* path, bool allow_root, ps1_mmce_fs_result_t* result, bool* payload_omitted);

/* ---- disc commands (ps1_mmce_fs_disc_commands.c) ---- */
void ps1_fs_cmd_open_disc(fs_command_phase_t phase);
void ps1_fs_cmd_open_disc_blob(fs_command_phase_t phase);
void ps1_fs_cmd_set_disc_overlay(fs_command_phase_t phase);
void ps1_fs_cmd_change_disc(fs_command_phase_t phase);
void ps1_fs_cmd_read_sectors(void); /* polled as READ_FILE */
void ps1_fs_cmd_read_sectors_burst(bool next);
void ps1_fs_cmd_get_toc(void);
void ps1_fs_cmd_get_subq(void);
void ps1_fs_cmd_get_subq_at(void);
