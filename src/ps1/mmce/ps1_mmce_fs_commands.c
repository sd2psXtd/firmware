/* Core 1 side of MMCE FS: files, directories and the routing of command 0x28.
 * Disc images: ps1_mmce_fs_disc_commands.c. */
#include "ps1_mmce_fs_commands.h"
#include "ps1_mmce_fs_wire.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "pico.h"
#include "pico/critical_section.h"
#include "pico/time.h"
#include "ps1/card_emu/ps1_card_backend.h"
#include "ps1/card_emu/ps1_memory_card.h"
#include "ps1_mmce_fs.h"

#define MMCE_FS_CAPABILITY_SENTINEL 0xFFU

#define U16_BE(value) (uint8_t)((value) >> 8U), (uint8_t)(value)
static const uint8_t fs_capabilities_frame[] = {
    PS1_MMCE_FS_RESULT_OK,
    'M', 'F', 'S', '1',
    U16_BE(PS1_MMCE_FS_PROTOCOL_VERSION),
    PS1_MMCE_FS_BUFFER_COUNT,
    8U, /* read block size as a shift */
    U16_BE(PS1_MMCE_FS_MAX_READ_BLOCKS),
    U16_BE(PS1_MMCE_FS_MAX_TRANSFER),
    U16_BE(PS1_MMCE_FS_MAX_PATH),
    PS1_MMCE_FS_MAX_HANDLES,
    0x3FU, /* supported open flags */
    MMCE_FS_CAPABILITY_SENTINEL,
};
_Static_assert(sizeof(fs_capabilities_frame) == 18U, "GET_CAPABILITIES frame");

#define fs_session ps1_fs_session

/* Streaming reads queue bytes without waiting for the client's after each. */
#define respondOrNextCmd(response) do { \
    if (!ps1_fs_wire_respond(response)) return; \
} while (0)

static bool fs_abort_issued;

void ps1_mmce_fs_commands_abort(void) {
    ps1_mmce_fs_abort();
    ps1_fs_session_clear();
    fs_abort_issued = true;
}

static bool __time_critical_func(fs_utf8_valid)(const uint8_t* text, size_t length) {
    size_t index = 0U;
    bool valid = true;
    while (index < length && valid) {
        uint8_t first = text[index++];
        uint32_t codepoint = 0U;
        uint8_t continuation_count = 0U;
        if (first < 0x80U) {
            continue;
        }
        if (first >= 0xC2U && first <= 0xDFU) {
            codepoint = first & 0x1FU;
            continuation_count = 1U;
        } else if (first >= 0xE0U && first <= 0xEFU) {
            codepoint = first & 0x0FU;
            continuation_count = 2U;
        } else if (first >= 0xF0U && first <= 0xF4U) {
            codepoint = first & 0x07U;
            continuation_count = 3U;
        } else {
            valid = false;
        }
        valid = valid && index + continuation_count <= length;
        for (uint8_t i = 0U; i < continuation_count && valid; ++i) {
            uint8_t continuation = text[index++];
            valid = (continuation & 0xC0U) == 0x80U;
            codepoint = (codepoint << 6U) | (continuation & 0x3FU);
        }
        if ((continuation_count == 1U && codepoint < 0x80U) || (continuation_count == 2U && codepoint < 0x800U) ||
            (continuation_count == 3U && codepoint < 0x10000U) || (codepoint >= 0xD800U && codepoint <= 0xDFFFU) || codepoint > 0x10FFFFU) {
            valid = false;
        }
    }
    return valid;
}

static bool __time_critical_func(fs_component_is_dot)(const char* component, size_t length) {
    return (length == 1U && component[0] == '.') || (length == 2U && component[0] == '.' && component[1] == '.');
}

static ps1_mmce_fs_result_t __time_critical_func(fs_validate_path_components)(const char* path, size_t text_length) {
    size_t component_start = 0U;
    ps1_mmce_fs_result_t result = PS1_MMCE_FS_RESULT_OK;
    for (size_t index = 0U; index < text_length && result == PS1_MMCE_FS_RESULT_OK; ++index) {
        uint8_t byte = (uint8_t)path[index];
        if (byte == '\\') {
            result = PS1_MMCE_FS_RESULT_ACCESS;
        } else if ((byte >= 0x01U && byte <= 0x1FU) || byte == 0x7FU) {
            result = PS1_MMCE_FS_RESULT_INVALID;
        } else if (byte == '/') {
            size_t component_length = index - component_start;
            if (component_length == 0U || fs_component_is_dot(&path[component_start], component_length)) {
                result = PS1_MMCE_FS_RESULT_ACCESS;
            }
            component_start = index + 1U;
        }
    }
    if (result == PS1_MMCE_FS_RESULT_OK && fs_component_is_dot(&path[component_start], text_length - component_start)) {
        result = PS1_MMCE_FS_RESULT_ACCESS;
    }
    return result;
}

static ps1_mmce_fs_result_t __time_critical_func(fs_validate_path)(const char* path, uint16_t length, bool allow_root) {
    size_t text_length = length - 1U;
    ps1_mmce_fs_result_t result = PS1_MMCE_FS_RESULT_OK;
    if (path[length - 1U] != '\0' || memchr(path, '\0', text_length) != NULL) {
        result = PS1_MMCE_FS_RESULT_INVALID;
    } else if (text_length == 0U) {
        result = allow_root ? PS1_MMCE_FS_RESULT_OK : PS1_MMCE_FS_RESULT_ACCESS;
    } else if (path[0] == '/' || path[text_length - 1U] == '/') {
        result = PS1_MMCE_FS_RESULT_ACCESS;
    } else {
        result = fs_validate_path_components(path, text_length);
        if (result == PS1_MMCE_FS_RESULT_OK && !fs_utf8_valid((const uint8_t*)path, text_length)) {
            result = PS1_MMCE_FS_RESULT_INVALID;
        }
    }
    return result;
}

bool __time_critical_func(ps1_fs_receive_path)(char* path, bool allow_root, ps1_mmce_fs_result_t* result, bool* payload_omitted) {
    uint32_t length;
    *result = PS1_MMCE_FS_RESULT_OK;
    *payload_omitted = false;
    if (!ps1_fs_wire_receive_number(&length, 2U)) {
        return false;
    }
    if (length == 0U && allow_root) {
        path[0] = '\0';
    } else if (length == 0U || length > PS1_MMCE_FS_MAX_PATH) {
        *result = length == 0U ? PS1_MMCE_FS_RESULT_INVALID : PS1_MMCE_FS_RESULT_NAME_TOO_LONG;
        *payload_omitted = true;
    } else {
        if (!ps1_fs_wire_receive(path, length)) {
            return false;
        }
        *result = fs_validate_path(path, (uint16_t)length, allow_root);
    }
    return true;
}

static void __time_critical_func(fs_cmd_get_capabilities)(void) {
    uint8_t frame[sizeof(fs_capabilities_frame)]; /* no flash access between the bytes */
    memcpy(frame, fs_capabilities_frame, sizeof(frame));
    ps1_fs_send_frame(frame, sizeof(frame));
}

static void __time_critical_func(fs_cmd_open)(ps1_mmce_fs_command_t command, fs_command_phase_t phase) {
    if (phase == FS_PHASE_POLL) {
        ps1_fs_poll_open_result();
        return;
    }
    const bool directory = command == PS1_MMCE_FS_CMD_OPEN_DIR;
    ps1_mmce_fs_op_data_t* op_data = ps1_fs_prepare_operation();
    ps1_mmce_fs_result_t result;
    bool payload_omitted;
    if (op_data == NULL) {
        ps1_fs_send_open_result(PS1_MMCE_FS_RESULT_INTERNAL, 0xFFU);
    } else if ((directory || ps1_fs_wire_receive(&op_data->flags, 1U)) &&
               ps1_fs_receive_path(op_data->path[0], directory, &result, &payload_omitted)) {
        if (result != PS1_MMCE_FS_RESULT_OK) {
            ps1_fs_send_open_result(result, 0xFFU);
        } else {
            ps1_fs_start_operation(command, FS_STAGE_RESULT, directory ? PS1_MMCE_FS_OP_OPEN_DIR : PS1_MMCE_FS_OP_OPEN_FILE);
        }
    }
}

/* Commands whose only parameter is a handle. */
static void __time_critical_func(fs_start_handle_operation)(ps1_mmce_fs_command_t command, ps1_mmce_fs_operation_t operation) {
    ps1_mmce_fs_op_data_t* op_data = ps1_fs_prepare_operation();
    if (op_data == NULL) {
        ps1_fs_send_result(PS1_MMCE_FS_RESULT_INTERNAL);
    } else if (ps1_fs_wire_receive(&op_data->handle, 1U)) {
        ps1_fs_start_operation(command, FS_STAGE_RESULT, operation);
    }
}

static void __time_critical_func(fs_cmd_close)(ps1_mmce_fs_command_t command, fs_command_phase_t phase) {
    if (phase == FS_PHASE_POLL) {
        ps1_fs_poll_status_result();
    } else {
        fs_start_handle_operation(command, command == PS1_MMCE_FS_CMD_CLOSE_DIR    ? PS1_MMCE_FS_OP_CLOSE_DIR
                                           : command == PS1_MMCE_FS_CMD_CLOSE_DISC ? PS1_MMCE_FS_OP_CLOSE_DISC
                                           : command == PS1_MMCE_FS_CMD_CLOSE_ALL  ? PS1_MMCE_FS_OP_CLOSE_ALL
                                                                                   : PS1_MMCE_FS_OP_CLOSE_FILE);
    }
}

static void __time_critical_func(fs_send_read_footer)(void) {
    uint32_t count = fs_session.bytes_transferred;
    ps1_mmce_fs_result_t result = fs_session.read_result;
    /* Retire the session before sending. If the footer is interrupted,
       the client recovers with ABORT and a fresh read at a known offset. */
    ps1_fs_session_clear();
    ps1_fs_send_stream_footer(result, count);
    if (ps1_card_active) {
        ps1_mmce_fs_finish_read();
    }
}

static uint8_t __time_critical_func(fs_read_buffer_state)(ps1_mmce_fs_op_data_t* op_data, uint8_t index) {
    critical_section_enter_blocking(&ps1_mmce_fs_crit);
    uint8_t state = op_data->buffer_state[index];
    critical_section_exit(&ps1_mmce_fs_crit);
    return state;
}

/* Streaming reads enqueue bytes without the receive interleave of result frames. */
/* READ_FILE / READ_AT block: status, sequence:u16, length:u16, then the bytes. */
static void __time_critical_func(fs_send_block_header)(uint16_t block_length) {
    const uint8_t header[] = {MMCE_FS_STREAM_BLOCK_READY, U16_BE(fs_session.block_sequence), U16_BE(block_length)};
    for (unsigned index = 0U; index < sizeof(header); ++index) {
        respondOrNextCmd(header[index]);
    }
}

static void __time_critical_func(fs_end_read_stream)(ps1_mmce_fs_result_t result) {
    fs_session.read_result = result;
    fs_session.stage = FS_STAGE_READ_FOOTER;
    fs_send_read_footer();
}

static void __time_critical_func(fs_send_read_block)(ps1_mmce_fs_op_data_t* op_data, uint8_t tail, uint16_t block_length, bool* complete) {
    fs_send_block_header(block_length);
    for (uint16_t index = 0U; index < block_length; ++index) {
        respondOrNextCmd(op_data->buffer[tail][index]);
    }
    *complete = ps1_card_active;
}

static uint8_t __time_critical_func(fs_next_read_block_available)(ps1_mmce_fs_op_data_t* op_data, uint8_t state, uint8_t next_tail, uint16_t block_length) {
    uint8_t available = 0U;
    if (state == PS1_MMCE_FS_BUFFER_READY && fs_session.bytes_transferred + block_length < fs_session.requested_bytes) {
        uint64_t deadline = time_us_64() + MMCE_FS_READ_LOOKAHEAD_US;
        while (!available && ps1_card_active && time_us_64() < deadline) {
            uint8_t next_state = fs_read_buffer_state(op_data, next_tail);
            available = next_state == PS1_MMCE_FS_BUFFER_READY;
            if (next_state == PS1_MMCE_FS_BUFFER_INVALID || ps1_mmce_fs_is_ready()) {
                break;
            }
        }
    }
    return available;
}

static void __time_critical_func(fs_release_read_block)(ps1_mmce_fs_op_data_t* op_data, uint8_t tail, uint8_t next_tail, uint16_t block_length) {
    fs_session.bytes_transferred += block_length;
    fs_session.block_sequence++;
    critical_section_enter_blocking(&ps1_mmce_fs_crit);
    op_data->buffer_state[tail] = PS1_MMCE_FS_BUFFER_NOT_READY;
    critical_section_exit(&ps1_mmce_fs_crit);
    op_data->tail_idx = next_tail;
}

static void __time_critical_func(fs_poll_read_blocks)(void) {
    ps1_mmce_fs_op_data_t* op_data = ps1_mmce_fs_get_op_data();
    bool continue_stream = true;
    while (continue_stream) {
        uint8_t tail = op_data->tail_idx;
        uint8_t state = fs_read_buffer_state(op_data, tail);
        if (state == PS1_MMCE_FS_BUFFER_NOT_READY) {
            if (!ps1_mmce_fs_is_ready()) {
                ps1_fs_send_busy();
            } else {
                fs_end_read_stream((ps1_mmce_fs_result_t)op_data->result);
            }
            break;
        }
        uint16_t block_length = op_data->buffer_length[tail];
        if (state == PS1_MMCE_FS_BUFFER_INVALID && block_length == 0U) {
            fs_end_read_stream((ps1_mmce_fs_result_t)op_data->result);
            break;
        }
        bool complete = false;
        fs_send_read_block(op_data, tail, block_length, &complete);
        if (!complete) {
            break;
        }
        uint8_t next_tail = (uint8_t)((tail + 1U) % PS1_MMCE_FS_BUFFER_COUNT);
        uint8_t available = fs_next_read_block_available(op_data, state, next_tail, block_length);
        /* Preserve the commit boundary before the availability byte. */
        fs_release_read_block(op_data, tail, next_tail, block_length);
        respondOrNextCmd(available);
        if (!ps1_card_active) {
            break;
        }
        if (state == PS1_MMCE_FS_BUFFER_INVALID) {
            fs_session.read_result = (ps1_mmce_fs_result_t)op_data->result;
            fs_session.stage = FS_STAGE_READ_FOOTER;
            respondOrNextCmd(0xFF);
            continue_stream = false;
        } else if (fs_session.bytes_transferred == fs_session.requested_bytes) {
            ps1_fs_session_clear();
            respondOrNextCmd(0xFF);
            if (ps1_card_active) {
                ps1_mmce_fs_finish_read();
            }
            continue_stream = false;
        } else if (!available) {
            respondOrNextCmd(0xFF);
            continue_stream = false;
        }
    }
}

static bool __time_critical_func(fs_read_length_valid)(uint32_t block_count, uint32_t final_length) {
    if (block_count == 0U) {
        return final_length == 0U;
    }
    return block_count <= PS1_MMCE_FS_MAX_READ_BLOCKS && final_length != 0U && final_length <= PS1_MMCE_FS_BLOCK_SIZE;
}

static uint32_t __time_critical_func(fs_read_length)(uint32_t block_count, uint32_t final_length) {
    return block_count == 0U ? 0U : (block_count - 1U) * PS1_MMCE_FS_BLOCK_SIZE + final_length;
}

static void __time_critical_func(fs_start_read)(void) {
    ps1_mmce_fs_op_data_t* op_data = ps1_fs_prepare_operation();
    uint32_t block_count, final_length;
    if (op_data == NULL) {
        ps1_fs_send_stream_footer(PS1_MMCE_FS_RESULT_INTERNAL, 0U);
        return;
    }
    if (!ps1_fs_wire_receive(&op_data->handle, 1U) || !ps1_fs_wire_receive_number(&block_count, 2U) ||
        !ps1_fs_wire_receive_number(&final_length, 2U)) {
        return;
    }
    if (!fs_read_length_valid(block_count, final_length)) {
        ps1_fs_send_stream_footer(PS1_MMCE_FS_RESULT_RANGE, 0U);
        return;
    }
    op_data->length = fs_read_length(block_count, final_length);
    fs_session.requested_bytes = op_data->length;
    ps1_fs_start_operation(PS1_MMCE_FS_CMD_READ_FILE, FS_STAGE_READ_BLOCK, PS1_MMCE_FS_OP_READ);
}

static void __time_critical_func(fs_cmd_read)(fs_command_phase_t phase) {
    if (phase == FS_PHASE_PARAMETERS) {
        fs_start_read();
    } else if (fs_session.stage == FS_STAGE_READ_FOOTER) {
        fs_send_read_footer();
    } else {
        fs_poll_read_blocks();
    }
}

/* ---- READ_AT: block stream from the read-ahead ring (ps1_mmce_fs_ra_t) ---- */
static uint32_t fs_ra_offset;          /* file offset of the session's next byte */
static uint8_t fs_ra_session_handle;

/* Bytes of the next block (at most want) the ring holds, and the ring state:
   PS1_MMCE_FS_RA_IDLE if the ring no longer belongs to this session. */
static uint16_t __time_critical_func(fs_ra_available)(ps1_mmce_fs_ra_t* ra, uint16_t want, uint8_t* state) {
    uint8_t st = __atomic_load_n(&ra->state, __ATOMIC_ACQUIRE);   /* before end: EOF/ERROR imply a final end */
    uint32_t end = __atomic_load_n(&ra->end, __ATOMIC_ACQUIRE);
    if (__atomic_load_n(&ra->kill, __ATOMIC_SEQ_CST) || ra->handle != fs_ra_session_handle ||
        st == PS1_MMCE_FS_RA_IDLE || end - fs_ra_offset > ra->mask + 1U) {
        *state = PS1_MMCE_FS_RA_IDLE;
        return 0U;
    }
    *state = st;
    uint32_t have = end - fs_ra_offset;
    return (uint16_t)(have < want ? have : want);
}

static void __time_critical_func(fs_send_ra_block)(ps1_mmce_fs_ra_t* ra, uint16_t block_length, bool* complete) {
    uint32_t offset = fs_ra_offset;
    const uint8_t* buffer = ra->buffer;
    uint32_t mask = ra->mask;
    fs_send_block_header(block_length);
    for (uint16_t index = 0U; index < block_length; ++index) {
        respondOrNextCmd(buffer[(offset + index) & mask]);
    }
    *complete = ps1_card_active;
}

/* Bytes of the session's next block. */
static uint16_t __time_critical_func(fs_ra_want)(void) {
    uint32_t remaining = fs_session.requested_bytes - fs_session.bytes_transferred;
    return remaining > PS1_MMCE_FS_BLOCK_SIZE ? PS1_MMCE_FS_BLOCK_SIZE : (uint16_t)remaining;
}

/* Same stream rules as fs_poll_read_blocks: each block is committed before
   its availability byte; a short block (end of file) is followed by the
   footer on the next POLL. */
static void __time_critical_func(fs_poll_read_at_blocks)(void) {
    ps1_mmce_fs_ra_t* ra = ps1_mmce_fs_get_ra();
    if (!ps1_mmce_fs_is_ready()) {
        ps1_fs_send_busy();
        return;
    }
    while (true) {
        uint16_t want = fs_ra_want();
        uint8_t state = PS1_MMCE_FS_RA_IDLE;
        uint16_t have = fs_ra_available(ra, want, &state);
        if (state == PS1_MMCE_FS_RA_IDLE) {
            int repositioned = ps1_mmce_fs_get_op_data()->result;
            fs_end_read_stream(repositioned != PS1_MMCE_FS_RESULT_OK ? (ps1_mmce_fs_result_t)repositioned : PS1_MMCE_FS_RESULT_INTERNAL);
            return;
        }
        if (have < want && state == PS1_MMCE_FS_RA_FILL) {
            ps1_fs_send_busy();
            return;
        }
        ps1_mmce_fs_result_t ended = state == PS1_MMCE_FS_RA_EOF ? PS1_MMCE_FS_RESULT_EOF : PS1_MMCE_FS_RESULT_IO_ERROR;
        if (have == 0U) {
            fs_end_read_stream(ended);
            return;
        }
        bool complete = false;
        fs_send_ra_block(ra, have, &complete);
        if (!complete) {
            return;
        }
        fs_ra_offset += have;
        fs_session.bytes_transferred += have;
        fs_session.block_sequence++;
        __atomic_store_n(&ra->start, fs_ra_offset, __ATOMIC_RELEASE);   /* commit: frees ring space */
        bool short_block = have < want;
        uint8_t available = 0U;
        if (!short_block && fs_session.bytes_transferred < fs_session.requested_bytes) {
            uint16_t next = fs_ra_want();
            uint64_t deadline = time_us_64() + MMCE_FS_READ_LOOKAHEAD_US;
            do {
                uint8_t next_state = PS1_MMCE_FS_RA_IDLE;
                if (fs_ra_available(ra, next, &next_state) == next) {
                    available = 1U;
                } else if (next_state != PS1_MMCE_FS_RA_FILL) {
                    break;
                }
            } while (!available && ps1_card_active && time_us_64() < deadline);
        }
        respondOrNextCmd(available);
        if (!ps1_card_active) {
            return;
        }
        if (short_block) {
            fs_session.read_result = ended;
            fs_session.stage = FS_STAGE_READ_FOOTER;
            respondOrNextCmd(0xFF);
            return;
        }
        if (fs_session.bytes_transferred == fs_session.requested_bytes) {
            ps1_fs_session_clear();
            respondOrNextCmd(0xFF);
            return;
        }
        if (!available) {
            respondOrNextCmd(0xFF);
            return;
        }
    }
}

static void __time_critical_func(fs_cmd_read_at)(fs_command_phase_t phase) {
    if (phase == FS_PHASE_PARAMETERS) {
        uint8_t handle = 0U;
        uint32_t offset = 0U;
        uint32_t block_count = 0U;
        uint32_t final_length = 0U;
        if (!ps1_fs_wire_receive(&handle, 1U) || !ps1_fs_wire_receive_number(&offset, 4U) ||
            !ps1_fs_wire_receive_number(&block_count, 2U) || !ps1_fs_wire_receive_number(&final_length, 2U)) {
            return;
        }
        uint32_t length = fs_read_length(block_count, final_length);
        if (!fs_read_length_valid(block_count, final_length) || length == 0U || length > UINT32_MAX - offset) {
            ps1_fs_send_stream_footer(PS1_MMCE_FS_RESULT_RANGE, 0U);
            return;
        }
        if (fs_session.command == PS1_MMCE_FS_CMD_READ_AT) {
            ps1_fs_session_clear();   /* a new READ_AT replaces an unfinished one */
        }
        if (fs_session.stage != FS_STAGE_NONE || !ps1_mmce_fs_is_ready()) {
            ps1_fs_send_stream_footer(PS1_MMCE_FS_RESULT_INTERNAL, 0U);
            return;
        }
        fs_session.command = PS1_MMCE_FS_CMD_READ_AT;
        fs_session.stage = FS_STAGE_READ_BLOCK;
        fs_session.requested_bytes = length;
        fs_ra_offset = offset;
        fs_ra_session_handle = handle;
        ps1_mmce_fs_ra_t* ra = ps1_mmce_fs_get_ra();
        uint8_t state = __atomic_load_n(&ra->state, __ATOMIC_ACQUIRE);
        uint32_t end = __atomic_load_n(&ra->end, __ATOMIC_ACQUIRE);
        if (handle != 0U && ra->handle == handle && !__atomic_load_n(&ra->kill, __ATOMIC_SEQ_CST) &&
            state != PS1_MMCE_FS_RA_IDLE && state != PS1_MMCE_FS_RA_ERROR &&
            ra->start <= offset && offset <= end) {
            __atomic_store_n(&ra->start, offset, __ATOMIC_RELEASE);   /* hit: drop what lies before */
            fs_poll_read_at_blocks();
        } else {
            /* miss: Core 0 restarts the ring at offset; no memset, the ring
               may share the op_data buffers and is refilled anyway */
            ps1_mmce_fs_op_data_t* op_data = ps1_mmce_fs_get_op_data();
            op_data->handle = handle;
            op_data->offset = (int64_t)offset;
            op_data->result = PS1_MMCE_FS_RESULT_INTERNAL;
            ps1_mmce_fs_signal_operation(PS1_MMCE_FS_OP_READ_AT);
            ps1_fs_send_busy();
        }
    } else if (phase == FS_PHASE_POLL) {
        if (fs_session.stage == FS_STAGE_READ_FOOTER) {
            fs_send_read_footer();
        } else {
            fs_poll_read_at_blocks();
        }
    }
}

/* Consume completion once before any next-header macro can interrupt the poll. */
static ps1_mmce_fs_result_t __time_critical_func(fs_consume_write_completion)(ps1_mmce_fs_op_data_t* op_data) {
    uint32_t written_bytes = op_data->bytes_written;
    uint16_t pending_bytes = fs_session.pending_write_bytes;
    op_data->bytes_written = 0U;
    fs_session.pending_write_bytes = 0U;
    ps1_mmce_fs_result_t result = PS1_MMCE_FS_RESULT_INTERNAL;
    if (written_bytes <= pending_bytes) {
        if (pending_bytes != 0U) {
            fs_session.bytes_transferred += written_bytes;
        }
        /* The worker reports every short write as IO_ERROR. */
        result = (ps1_mmce_fs_result_t)op_data->result;
    }
    return result;
}

static void __time_critical_func(fs_finish_write)(ps1_mmce_fs_result_t result) {
    uint32_t count = fs_session.bytes_transferred;
    ps1_fs_session_clear();
    ps1_fs_send_stream_footer(result, count);
}

/* Status, sequence:u16, length:u16, then the bytes. False: the selection ended. */
static bool __time_critical_func(fs_receive_write_block)(ps1_mmce_fs_op_data_t* op_data, uint16_t expected_bytes, ps1_mmce_fs_result_t* result) {
    const uint8_t ready = MMCE_FS_STREAM_BLOCK_READY;
    uint32_t sequence, block_length;
    /* Drain the client's status slot before receiving the block header. */
    if (!ps1_fs_wire_send(&ready, 1U) || !ps1_fs_wire_receive_number(&sequence, 2U) || !ps1_fs_wire_receive_number(&block_length, 2U)) {
        return false;
    }
    if (sequence != fs_session.block_sequence || block_length != expected_bytes) {
        *result = PS1_MMCE_FS_RESULT_INVALID;
        return true;
    }
    *result = PS1_MMCE_FS_RESULT_OK;
    return ps1_fs_wire_receive(op_data->buffer[0], block_length);
}

static void __time_critical_func(fs_poll_write_block)(void) {
    if (!ps1_mmce_fs_is_ready()) {
        ps1_fs_send_busy();
    } else {
        ps1_mmce_fs_op_data_t* op_data = ps1_mmce_fs_get_op_data();
        ps1_mmce_fs_result_t result = fs_consume_write_completion(op_data);
        uint32_t remaining_bytes = fs_session.requested_bytes - fs_session.bytes_transferred;
        if (result != PS1_MMCE_FS_RESULT_OK || remaining_bytes == 0U) {
            fs_finish_write(result);
        } else {
            uint16_t block_length = remaining_bytes > PS1_MMCE_FS_BLOCK_SIZE ? PS1_MMCE_FS_BLOCK_SIZE : (uint16_t)remaining_bytes;
            if (!fs_receive_write_block(op_data, block_length, &result)) {
                return;
            }
            if (result != PS1_MMCE_FS_RESULT_OK) {
                fs_finish_write(result);
            } else {
                fs_session.pending_write_bytes = block_length;
                op_data->buffer_length[0] = block_length;
                ps1_mmce_fs_signal_operation(PS1_MMCE_FS_OP_WRITE);
                fs_session.block_sequence++;
                ps1_fs_send_busy();
            }
        }
    }
}

/* handle, length:u32 */
static void __time_critical_func(fs_cmd_write)(fs_command_phase_t phase) {
    if (phase == FS_PHASE_POLL) {
        fs_poll_write_block();
        return;
    }
    ps1_mmce_fs_op_data_t* op_data = ps1_fs_prepare_operation();
    if (op_data == NULL) {
        ps1_fs_send_stream_footer(PS1_MMCE_FS_RESULT_INTERNAL, 0U);
    } else if (ps1_fs_wire_receive(&op_data->handle, 1U) && ps1_fs_wire_receive_number(&op_data->length, 4U)) {
        if (op_data->length > PS1_MMCE_FS_MAX_TRANSFER) {
            ps1_fs_send_stream_footer(PS1_MMCE_FS_RESULT_RANGE, 0U);
        } else {
            fs_session.requested_bytes = op_data->length;
            /* Buffer 0 is empty: the first worker run only validates access. */
            ps1_fs_start_operation(PS1_MMCE_FS_CMD_WRITE_FILE, FS_STAGE_WRITE_BLOCK, PS1_MMCE_FS_OP_WRITE);
        }
    }
}

static void __time_critical_func(fs_poll_seek)(void) {
    if (!ps1_mmce_fs_is_ready()) {
        ps1_fs_send_busy();
        return;
    }
    const ps1_mmce_fs_op_data_t* op_data = ps1_mmce_fs_get_op_data();
    uint8_t frame[9] = {(uint8_t)op_data->result};
    ps1_fs_wire_put(frame + 1, op_data->result == PS1_MMCE_FS_RESULT_OK ? op_data->position : 0U, 8U);
    ps1_fs_session_clear();
    ps1_fs_send_frame(frame, sizeof(frame));
}

/* handle, offset:s64, whence */
static void __time_critical_func(fs_cmd_seek)(fs_command_phase_t phase) {
    if (phase == FS_PHASE_POLL) {
        fs_poll_seek();
        return;
    }
    ps1_mmce_fs_op_data_t* op_data = ps1_fs_prepare_operation();
    uint32_t high, low;
    if (op_data == NULL) {
        ps1_fs_send_result(PS1_MMCE_FS_RESULT_INTERNAL);
    } else if (ps1_fs_wire_receive(&op_data->handle, 1U) && ps1_fs_wire_receive_number(&high, 4U) &&
               ps1_fs_wire_receive_number(&low, 4U) && ps1_fs_wire_receive(&op_data->whence, 1U)) {
        op_data->offset = (int64_t)((uint64_t)high << 32U | low);
        ps1_fs_start_operation(PS1_MMCE_FS_CMD_SEEK_FILE, FS_STAGE_RESULT, PS1_MMCE_FS_OP_SEEK_FILE);
    }
}

static ps1_mmce_fs_operation_t __time_critical_func(fs_path_operation)(ps1_mmce_fs_command_t command) {
    ps1_mmce_fs_operation_t operation = PS1_MMCE_FS_OP_NONE;
    switch (command) {
        case PS1_MMCE_FS_CMD_REMOVE_FILE: operation = PS1_MMCE_FS_OP_REMOVE_FILE; break;
        case PS1_MMCE_FS_CMD_CREATE_DIR: operation = PS1_MMCE_FS_OP_CREATE_DIR; break;
        case PS1_MMCE_FS_CMD_REMOVE_DIR: operation = PS1_MMCE_FS_OP_REMOVE_DIR; break;
        default: break;
    }
    return operation;
}

static void __time_critical_func(fs_cmd_path)(ps1_mmce_fs_command_t command, fs_command_phase_t phase) {
    if (phase == FS_PHASE_POLL) {
        ps1_fs_poll_status_result();
        return;
    }
    ps1_mmce_fs_op_data_t* op_data = ps1_fs_prepare_operation();
    ps1_mmce_fs_result_t result;
    bool payload_omitted;
    if (op_data == NULL) {
        ps1_fs_send_result(PS1_MMCE_FS_RESULT_INTERNAL);
    } else if (ps1_fs_receive_path(op_data->path[0], false, &result, &payload_omitted)) {
        if (result != PS1_MMCE_FS_RESULT_OK) {
            ps1_fs_send_result(result);
        } else {
            ps1_fs_start_operation(command, FS_STAGE_RESULT, fs_path_operation(command));
        }
    }
}

/* Receives both paths before reporting validation errors, except when an
   invalid source length tells the client to omit the remaining payload. */
static void __time_critical_func(fs_cmd_rename)(fs_command_phase_t phase) {
    if (phase == FS_PHASE_POLL) {
        ps1_fs_poll_status_result();
        return;
    }
    ps1_mmce_fs_op_data_t* op_data = ps1_fs_prepare_operation();
    ps1_mmce_fs_result_t source, destination = PS1_MMCE_FS_RESULT_OK;
    bool payload_omitted;
    if (op_data == NULL) {
        ps1_fs_send_result(PS1_MMCE_FS_RESULT_INTERNAL);
        return;
    }
    if (!ps1_fs_receive_path(op_data->path[0], false, &source, &payload_omitted) ||
        (!payload_omitted && !ps1_fs_receive_path(op_data->path[1], false, &destination, &payload_omitted))) {
        return;
    }
    if (source != PS1_MMCE_FS_RESULT_OK || destination != PS1_MMCE_FS_RESULT_OK) {
        ps1_fs_send_result(source != PS1_MMCE_FS_RESULT_OK ? source : destination);
    } else {
        ps1_fs_start_operation(PS1_MMCE_FS_CMD_RENAME, FS_STAGE_RESULT, PS1_MMCE_FS_OP_RENAME);
    }
}

/* result, type, size:u64, name length:u16, name; only the result unless OK.
   An interrupted answer stays: the client can poll it again. */
static void __time_critical_func(fs_poll_read_dir)(void) {
    if (!ps1_mmce_fs_is_ready()) {
        ps1_fs_send_busy();
        return;
    }
    const ps1_mmce_fs_op_data_t* op_data = ps1_mmce_fs_get_op_data();
    uint8_t header[12] = {(uint8_t)op_data->result, op_data->entry_type};
    if (op_data->result != PS1_MMCE_FS_RESULT_OK) {
        if (ps1_fs_wire_send(header, 1U)) {
            ps1_fs_session_clear();
            ps1_fs_wire_respond(0xFF);
        }
        return;
    }
    ps1_fs_wire_put(ps1_fs_wire_put(header + 2, op_data->entry_size, 8U), op_data->name_length, 2U);
    if (ps1_fs_wire_send(header, sizeof(header)) && ps1_fs_wire_send(op_data->name, op_data->name_length)) {
        ps1_fs_session_clear();
        /* Next entry requires fresh READ_DIR params, never prefetch here. */
        ps1_fs_send_busy();
    }
}

static void __time_critical_func(fs_cmd_read_dir)(fs_command_phase_t phase) {
    if (phase == FS_PHASE_POLL) {
        fs_poll_read_dir();
    } else {
        fs_start_handle_operation(PS1_MMCE_FS_CMD_READ_DIR, PS1_MMCE_FS_OP_READ_DIR);
    }
}

/* Keep command routing in the entry point to avoid another SIO stack frame. */
static inline __attribute__((always_inline)) void __time_critical_func(fs_dispatch_command)(ps1_mmce_fs_command_t command, fs_command_phase_t phase) {
    switch (command) {
        case PS1_MMCE_FS_CMD_GET_CAPABILITIES: fs_cmd_get_capabilities(); break;
        case PS1_MMCE_FS_CMD_OPEN_FILE:
        case PS1_MMCE_FS_CMD_OPEN_DIR: fs_cmd_open(command, phase); break;
        case PS1_MMCE_FS_CMD_CLOSE_FILE:
        case PS1_MMCE_FS_CMD_CLOSE_DIR:
        case PS1_MMCE_FS_CMD_CLOSE_DISC:
        case PS1_MMCE_FS_CMD_CLOSE_ALL: fs_cmd_close(command, phase); break;
        case PS1_MMCE_FS_CMD_READ_FILE: fs_cmd_read(phase); break;
        case PS1_MMCE_FS_CMD_WRITE_FILE: fs_cmd_write(phase); break;
        case PS1_MMCE_FS_CMD_SEEK_FILE: fs_cmd_seek(phase); break;
        case PS1_MMCE_FS_CMD_REMOVE_FILE:
        case PS1_MMCE_FS_CMD_CREATE_DIR:
        case PS1_MMCE_FS_CMD_REMOVE_DIR: fs_cmd_path(command, phase); break;
        case PS1_MMCE_FS_CMD_RENAME: fs_cmd_rename(phase); break;
        case PS1_MMCE_FS_CMD_READ_DIR: fs_cmd_read_dir(phase); break;
        case PS1_MMCE_FS_CMD_READ_AT: fs_cmd_read_at(phase); break;
        /* disc images */
        case PS1_MMCE_FS_CMD_OPEN_DISC: ps1_fs_cmd_open_disc(phase); break;
        case PS1_MMCE_FS_CMD_OPEN_DISC_BLOB: ps1_fs_cmd_open_disc_blob(phase); break;
        case PS1_MMCE_FS_CMD_SET_DISC_OVERLAY: ps1_fs_cmd_set_disc_overlay(phase); break;
        case PS1_MMCE_FS_CMD_CHANGE_DISC: ps1_fs_cmd_change_disc(phase); break;
        case PS1_MMCE_FS_CMD_READ_SECTORS: ps1_fs_cmd_read_sectors(); break;
        case PS1_MMCE_FS_CMD_READ_SECTORS_BURST: ps1_fs_cmd_read_sectors_burst(false); break;
        case PS1_MMCE_FS_CMD_READ_NEXT_BURST: ps1_fs_cmd_read_sectors_burst(true); break;
        case PS1_MMCE_FS_CMD_GET_TOC: ps1_fs_cmd_get_toc(); break;
        case PS1_MMCE_FS_CMD_GET_SUBQ: ps1_fs_cmd_get_subq(); break;
        case PS1_MMCE_FS_CMD_GET_SUBQ_AT: ps1_fs_cmd_get_subq_at(); break;
        default:
            ps1_fs_session_clear();
            ps1_fs_send_result(PS1_MMCE_FS_RESULT_INTERNAL);
            break;
    }
}

static void __time_critical_func(fs_cmd_poll)(void) {
    uint8_t reserved;
    if (fs_session.stage == FS_STAGE_NONE) {
        ps1_fs_send_result(PS1_MMCE_FS_RESULT_INVALID);
    } else if (ps1_fs_wire_receive(&reserved, 1U)) {
        fs_dispatch_command(fs_session.command, FS_PHASE_POLL);
    }
}

/* Repeated ABORT polls one cancellation; it must not cancel the next op. */
static void __time_critical_func(fs_cmd_abort)(void) {
    if (fs_session.stage != FS_STAGE_NONE || !fs_abort_issued) {
        ps1_mmce_fs_commands_abort();
    }
    if (!ps1_mmce_fs_is_ready()) {
        ps1_fs_send_busy();
    } else {
        ps1_fs_wire_respond(0xFF);
    }
}

static inline __attribute__((always_inline)) bool fs_command_known(uint8_t subcommand) {
    const bool burst = subcommand == PS1_MMCE_FS_CMD_READ_SECTORS_BURST || subcommand == PS1_MMCE_FS_CMD_READ_NEXT_BURST;
    return subcommand <= PS1_MMCE_FS_CMD_CHANGE_DISC && (!burst || ps1_card_backend_get()->burst_arm != NULL);
}

void __time_critical_func(ps1_mmce_fs_command)(void) {
    uint8_t subcommand, reserved;
    /* The subcommand arrives in answer to 0x5A. */
    if (!ps1_fs_wire_exchange(0x5A, &subcommand)) {
        return;
    }
    if (subcommand == PS1_MMCE_FS_CMD_ABORT) {
        fs_cmd_abort();
        return;
    }
    fs_abort_issued = false;
    if (!fs_command_known(subcommand)) {
        ps1_mmce_fs_commands_abort();
        ps1_fs_wire_respond(0xFF);
        return;
    }
    if (!ps1_fs_wire_receive(&reserved, 1U)) {
        return;
    }
    if (reserved == PS1_MMCE_FS_FAST_ACK_REQUEST) {
        ps1_card_backend_get()->mmce_fast_ack();
    }
    if (subcommand == PS1_MMCE_FS_CMD_POLL) {
        fs_cmd_poll();
    } else {
        fs_dispatch_command((ps1_mmce_fs_command_t)subcommand, FS_PHASE_PARAMETERS);
    }
}
