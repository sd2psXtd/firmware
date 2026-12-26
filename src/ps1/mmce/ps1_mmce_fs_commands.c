#include "ps1_mmce_fs_commands.h"
#include "ps1/card_emu/ps1_card_backend.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "pico.h"
#include "pico/critical_section.h"
#include "pico/time.h"
#include "ps1/card_emu/ps1_memory_card.h"
#include "ps1_mmce_fs.h"
#include "ps1_mmce_fs_disc.h"

#define receiveOrNextCmd(cmd) do { \
    if (ps1_card_backend_get()->recv_mc(cmd) != PS1_RECEIVE_OK || !ps1_card_active) return; \
} while (0)

#define respondOrNextCmd(response) do { \
    if (!ps1_card_active) return; \
    ps1_card_backend_get()->respond(response); \
} while (0)

#define MMCE_FS_STREAM_BLOCK_READY 0x01U
#define MMCE_FS_STREAM_COMPLETE    0x02U
#define MMCE_FS_STREAM_ZEROS       0xACU /* bursts only; far from the others */
#define MMCE_FS_STATUS_BUSY        0xF0U
#define MMCE_FS_READ_LOOKAHEAD_US   1000U
#define MMCE_FS_CAPABILITIES_SIZE   16U
#define MMCE_FS_CAPABILITY_SENTINEL 0xFFU

typedef struct {
    char magic[4];
    uint16_t protocol_version;
    uint8_t read_buffer_count;
    uint8_t read_block_shift;
    uint16_t max_read_blocks;
    uint16_t max_write_bytes;
    uint16_t max_path_bytes;
    uint8_t max_handles;
    uint8_t supported_open_flags;
} fs_capabilities_t;

static const fs_capabilities_t fs_capabilities = {
    .magic = {'M', 'F', 'S', '1'},
    .protocol_version = PS1_MMCE_FS_PROTOCOL_VERSION,
    .read_buffer_count = PS1_MMCE_FS_BUFFER_COUNT,
    .read_block_shift = 8U,
    .max_read_blocks = PS1_MMCE_FS_MAX_READ_BLOCKS,
    .max_write_bytes = PS1_MMCE_FS_MAX_TRANSFER,
    .max_path_bytes = PS1_MMCE_FS_MAX_PATH,
    .max_handles = PS1_MMCE_FS_MAX_HANDLES,
    .supported_open_flags = 0x3FU,
};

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

static fs_session_t fs_session;
static bool fs_abort_issued;

static void fs_session_clear(void) {
    memset(&fs_session, 0, sizeof(fs_session));
}

void ps1_mmce_fs_commands_abort(void) {
    ps1_mmce_fs_abort();
    fs_session_clear();
    fs_abort_issued = true;
}

static void __time_critical_func(fs_respond_busy)(void) {
    uint8_t _;
    respondOrNextCmd(MMCE_FS_STATUS_BUSY);
    receiveOrNextCmd(&_);
    respondOrNextCmd(0xFF);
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

/* An invalid length omits the payload, including the second RENAME path.
   Completion distinguishes macro exits from a fully received invalid path. */
static void __time_critical_func(fs_receive_path)(char* path, bool allow_root, bool* complete, ps1_mmce_fs_result_t* result, bool* payload_omitted) {
    uint8_t high = 0U;
    uint8_t low = 0U;
    *complete = false;
    *result = PS1_MMCE_FS_RESULT_OK;
    *payload_omitted = false;
    respondOrNextCmd(0x00);
    receiveOrNextCmd(&high);
    respondOrNextCmd(0x00);
    receiveOrNextCmd(&low);
    uint16_t length = ((uint16_t)high << 8U) | low;
    if (length == 0U) {
        if (allow_root) {
            path[0] = '\0';
        } else {
            *result = PS1_MMCE_FS_RESULT_INVALID;
            *payload_omitted = true;
        }
    } else if (length > PS1_MMCE_FS_MAX_PATH) {
        *result = PS1_MMCE_FS_RESULT_NAME_TOO_LONG;
        *payload_omitted = true;
    } else {
        for (uint16_t index = 0U; index < length; ++index) {
            uint8_t byte = 0U;
            respondOrNextCmd(0x00);
            receiveOrNextCmd(&byte);
            path[index] = (char)byte;
        }
        *result = fs_validate_path(path, length, allow_root);
    }
    *complete = true;
}

static bool __time_critical_func(fs_receive_u32)(uint32_t* value) {
    uint32_t received = 0U;
    bool complete = ps1_card_active;
    for (unsigned index = 0U; index < 4U && complete; ++index) {
        uint8_t byte = 0U;
        ps1_card_backend_get()->respond(0x00);
        complete = ps1_card_backend_get()->recv_mc(&byte) == PS1_RECEIVE_OK && ps1_card_active;
        received = (received << 8U) | byte;
    }
    if (complete) {
        *value = received;
    }
    return complete;
}

static bool __time_critical_func(fs_receive_u64)(uint64_t* value) {
    uint32_t high = 0U;
    uint32_t low = 0U;
    bool complete = fs_receive_u32(&high) && fs_receive_u32(&low);
    if (complete) {
        *value = ((uint64_t)high << 32U) | low;
    }
    return complete;
}

static bool __time_critical_func(fs_receive_u16)(uint16_t* value) {
    uint16_t received = 0U;
    bool complete = ps1_card_active;
    for (unsigned index = 0U; index < 2U && complete; ++index) {
        uint8_t byte = 0U;
        ps1_card_backend_get()->respond(0x00);
        complete = ps1_card_backend_get()->recv_mc(&byte) == PS1_RECEIVE_OK && ps1_card_active;
        received = (uint16_t)((received << 8U) | byte);
    }
    if (complete) {
        *value = received;
    }
    return complete;
}

static void __time_critical_func(fs_send_result_frame)(ps1_mmce_fs_result_t result) {
    uint8_t _;
    respondOrNextCmd((uint8_t)result);          receiveOrNextCmd(&_);
    respondOrNextCmd(0xFF);
}

static void __time_critical_func(fs_send_open_result_frame)(ps1_mmce_fs_result_t result, uint8_t handle) {
    uint8_t _;
    uint8_t retVal = result == PS1_MMCE_FS_RESULT_OK ? handle : 0xFFU;
    respondOrNextCmd((uint8_t)result);                  receiveOrNextCmd(&_);
    respondOrNextCmd(retVal);                           receiveOrNextCmd(&_);
    if (result == PS1_MMCE_FS_RESULT_OK) {
        ps1_mmce_fs_mark_handle_delivered(handle);
    }
    respondOrNextCmd(0xFF);
}

static void __time_critical_func(fs_send_stream_footer)(ps1_mmce_fs_result_t result, uint32_t count) {
    uint8_t _;
    respondOrNextCmd(MMCE_FS_STREAM_COMPLETE);    receiveOrNextCmd(&_);
    respondOrNextCmd((uint8_t)result);            receiveOrNextCmd(&_);
    respondOrNextCmd((uint8_t)(count >> 24U));    receiveOrNextCmd(&_);
    respondOrNextCmd((uint8_t)(count >> 16U));    receiveOrNextCmd(&_);
    respondOrNextCmd((uint8_t)(count >> 8U));     receiveOrNextCmd(&_);
    respondOrNextCmd((uint8_t)count);             receiveOrNextCmd(&_);
    respondOrNextCmd(0xFF);
}

static uint8_t* __time_critical_func(fs_serialize_u16_be)(uint8_t* output, uint16_t value) {
    output[0] = (uint8_t)(value >> 8U);
    output[1] = (uint8_t)value;
    return output + 2U;
}

/* Serialize fields explicitly; native struct padding and byte order are not wire data. */
static void __time_critical_func(fs_serialize_capabilities)(const fs_capabilities_t* capabilities, uint8_t* output) {
    memcpy(output, capabilities->magic, sizeof(capabilities->magic));
    uint8_t* next_byte = output + sizeof(capabilities->magic);
    next_byte = fs_serialize_u16_be(next_byte, capabilities->protocol_version);
    *next_byte++ = capabilities->read_buffer_count;
    *next_byte++ = capabilities->read_block_shift;
    next_byte = fs_serialize_u16_be(next_byte, capabilities->max_read_blocks);
    next_byte = fs_serialize_u16_be(next_byte, capabilities->max_write_bytes);
    next_byte = fs_serialize_u16_be(next_byte, capabilities->max_path_bytes);
    *next_byte++ = capabilities->max_handles;
    *next_byte = capabilities->supported_open_flags;
}

static void __time_critical_func(fs_cmd_get_capabilities)(void) {
    uint8_t discarded_byte = 0U;
    respondOrNextCmd(PS1_MMCE_FS_RESULT_OK);
    receiveOrNextCmd(&discarded_byte);

    uint8_t serialized_capabilities[MMCE_FS_CAPABILITIES_SIZE];
    fs_serialize_capabilities(&fs_capabilities, serialized_capabilities);
    for (size_t index = 0U; index < sizeof(serialized_capabilities); ++index) {
        respondOrNextCmd(serialized_capabilities[index]);
        receiveOrNextCmd(&discarded_byte);
    }

    /* The capability sentinel is acknowledged; the selection terminator is final. */
    respondOrNextCmd(MMCE_FS_CAPABILITY_SENTINEL);
    receiveOrNextCmd(&discarded_byte);
    respondOrNextCmd(0xFF);
}
/* Request preparation is allowed only while both the session and worker are idle. */
static ps1_mmce_fs_op_data_t* __time_critical_func(fs_prepare_operation)(void) {
    ps1_mmce_fs_op_data_t* op_data = NULL;
    if (fs_session.command == PS1_MMCE_FS_CMD_READ_AT) {
        fs_session_clear();   /* positionless; nothing to rewind */
    }
    /* The READ_AT ring shares op_data buffers (non-PSRAM) and file positions. */
    if (fs_session.stage == FS_STAGE_NONE && ps1_mmce_fs_is_ready() && ps1_mmce_fs_ra_quiesce()) {
        op_data = ps1_mmce_fs_get_op_data();
        memset(op_data, 0, sizeof(*op_data));
    }
    return op_data;
}

static void __time_critical_func(fs_start_operation)(ps1_mmce_fs_command_t command, fs_session_stage_t stage, ps1_mmce_fs_operation_t operation) {
    fs_session.command = command;
    fs_session.stage = stage;
    ps1_mmce_fs_signal_operation(operation);
    fs_respond_busy();
}

static void __time_critical_func(fs_poll_open_result)(void) {
    if (!ps1_mmce_fs_is_ready()) {
        fs_respond_busy();
    } else {
        ps1_mmce_fs_op_data_t* op_data = ps1_mmce_fs_get_op_data();
        uint8_t handle = op_data->handle;
        ps1_mmce_fs_result_t result = (ps1_mmce_fs_result_t)op_data->result;
        fs_session_clear();
        fs_send_open_result_frame(result, handle);
    }
}

static void __time_critical_func(fs_poll_status_result)(void) {
    if (!ps1_mmce_fs_is_ready()) {
        fs_respond_busy();
    } else {
        ps1_mmce_fs_result_t result = (ps1_mmce_fs_result_t)ps1_mmce_fs_get_op_data()->result;
        fs_session_clear();
        fs_send_result_frame(result);
    }
}

static void __time_critical_func(fs_cmd_open)(ps1_mmce_fs_command_t command, fs_command_phase_t phase) {
    if (phase == FS_PHASE_PARAMETERS) {
        ps1_mmce_fs_op_data_t* op_data = fs_prepare_operation();
        if (op_data == NULL) {
            fs_send_open_result_frame(PS1_MMCE_FS_RESULT_INTERNAL, 0xFFU);
        } else {
            bool directory = command == PS1_MMCE_FS_CMD_OPEN_DIR;
            bool disc = command == PS1_MMCE_FS_CMD_OPEN_DISC;
            if (command == PS1_MMCE_FS_CMD_OPEN_DISC_BLOB) {
                /* disc handle, tag[4], access; no path */
                respondOrNextCmd(0x00);
                receiveOrNextCmd(&op_data->handle);
                for (unsigned index = 0U; index < 4U; ++index) {
                    uint8_t byte = 0U;
                    respondOrNextCmd(0x00);
                    receiveOrNextCmd(&byte);
                    op_data->path[0][index] = (char)byte;
                }
                respondOrNextCmd(0x00);
                receiveOrNextCmd(&op_data->flags);
                if (ps1_card_active) {
                    fs_start_operation(command, FS_STAGE_RESULT, PS1_MMCE_FS_OP_OPEN_BLOB);
                }
                return;
            }
            if (!directory && !disc) {
                respondOrNextCmd(0x00);
                receiveOrNextCmd(&op_data->flags);
            }
            bool complete = false;
            bool payload_omitted = false;
            ps1_mmce_fs_result_t result = PS1_MMCE_FS_RESULT_OK;
            fs_receive_path(op_data->path[0], directory, &complete, &result, &payload_omitted);
            if (complete && ps1_card_active) {
                if (result != PS1_MMCE_FS_RESULT_OK) {
                    fs_send_open_result_frame(result, 0xFFU);
                } else {
                    fs_start_operation(command, FS_STAGE_RESULT,
                                       disc ? PS1_MMCE_FS_OP_OPEN_DISC
                                            : directory ? PS1_MMCE_FS_OP_OPEN_DIR : PS1_MMCE_FS_OP_OPEN_FILE);
                }
            }
        }
    } else if (phase == FS_PHASE_POLL) {
        fs_poll_open_result();
    }
}

static void __time_critical_func(fs_cmd_close)(ps1_mmce_fs_command_t command, fs_command_phase_t phase) {
    if (phase == FS_PHASE_PARAMETERS) {
        ps1_mmce_fs_op_data_t* op_data = fs_prepare_operation();
        if (op_data == NULL) {
            fs_send_result_frame(PS1_MMCE_FS_RESULT_INTERNAL);
        } else {
            respondOrNextCmd(0x00);
            receiveOrNextCmd(&op_data->handle);
            if (ps1_card_active) {
                fs_start_operation(command, FS_STAGE_RESULT,
                                   command == PS1_MMCE_FS_CMD_CLOSE_DIR    ? PS1_MMCE_FS_OP_CLOSE_DIR
                                   : command == PS1_MMCE_FS_CMD_CLOSE_DISC ? PS1_MMCE_FS_OP_CLOSE_DISC
                                   : command == PS1_MMCE_FS_CMD_CLOSE_ALL  ? PS1_MMCE_FS_OP_CLOSE_ALL
                                                                           : PS1_MMCE_FS_OP_CLOSE_FILE);
            }
        }
    } else if (phase == FS_PHASE_POLL) {
        fs_poll_status_result();
    }
}

static void __time_critical_func(fs_cmd_set_overlay)(fs_command_phase_t phase) {
    if (phase == FS_PHASE_PARAMETERS) {
        ps1_mmce_fs_op_data_t* op_data = fs_prepare_operation();
        if (op_data == NULL) {
            fs_send_result_frame(PS1_MMCE_FS_RESULT_INTERNAL);
            return;
        }
        respondOrNextCmd(0x00);
        receiveOrNextCmd(&op_data->handle);
        for (unsigned index = 0U; index < 4U; ++index) {
            uint8_t byte = 0U;
            respondOrNextCmd(0x00);
            receiveOrNextCmd(&byte);
            op_data->path[0][index] = (char)byte;
        }
        if (fs_receive_u32(&op_data->length) && ps1_card_active) {
            fs_start_operation(PS1_MMCE_FS_CMD_SET_DISC_OVERLAY, FS_STAGE_RESULT, PS1_MMCE_FS_OP_SET_OVERLAY);
        }
    } else if (phase == FS_PHASE_POLL) {
        fs_poll_status_result();
    }
}

static void __time_critical_func(fs_cmd_change_disc)(fs_command_phase_t phase) {
    if (phase == FS_PHASE_PARAMETERS) {
        ps1_mmce_fs_op_data_t* op_data = fs_prepare_operation();
        if (op_data == NULL) {
            fs_send_result_frame(PS1_MMCE_FS_RESULT_INTERNAL);
            return;
        }
        respondOrNextCmd(0x00);
        receiveOrNextCmd(&op_data->handle);
        respondOrNextCmd(0x00);
        receiveOrNextCmd(&op_data->flags);
        if (ps1_card_active) {
            fs_start_operation(PS1_MMCE_FS_CMD_CHANGE_DISC, FS_STAGE_RESULT, PS1_MMCE_FS_OP_CHANGE_DISC);
        }
    } else if (phase == FS_PHASE_POLL) {
        fs_poll_status_result();
    }
}

static void __time_critical_func(fs_send_read_footer)(void) {
    uint32_t count = fs_session.bytes_transferred;
    ps1_mmce_fs_result_t result = fs_session.read_result;
    /* Retire the session before sending. If the footer is interrupted,
       the client recovers with ABORT and a fresh read at a known offset. */
    fs_session_clear();
    fs_send_stream_footer(result, count);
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
    respondOrNextCmd(MMCE_FS_STREAM_BLOCK_READY);
    respondOrNextCmd((uint8_t)(fs_session.block_sequence >> 8U));
    respondOrNextCmd((uint8_t)fs_session.block_sequence);
    respondOrNextCmd((uint8_t)(block_length >> 8U));
    respondOrNextCmd((uint8_t)block_length);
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
                fs_respond_busy();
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
            fs_session_clear();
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

static bool __time_critical_func(fs_read_length_valid)(uint16_t block_count, uint16_t final_length) {
    bool valid = block_count <= PS1_MMCE_FS_MAX_READ_BLOCKS;
    valid = valid && (block_count == 0U ? final_length == 0U : final_length != 0U && final_length <= PS1_MMCE_FS_BLOCK_SIZE);
    return valid;
}

static void __time_critical_func(fs_cmd_read)(fs_command_phase_t phase) {
    if (phase == FS_PHASE_PARAMETERS) {
        ps1_mmce_fs_op_data_t* op_data = fs_prepare_operation();
        if (op_data == NULL) {
            fs_send_stream_footer(PS1_MMCE_FS_RESULT_INTERNAL, 0U);
        } else {
            respondOrNextCmd(0x00);
            receiveOrNextCmd(&op_data->handle);
            uint16_t block_count = 0U;
            uint16_t final_length = 0U;
            bool complete = fs_receive_u16(&block_count) && fs_receive_u16(&final_length);
            if (complete && ps1_card_active) {
                if (!fs_read_length_valid(block_count, final_length)) {
                    fs_send_stream_footer(PS1_MMCE_FS_RESULT_RANGE, 0U);
                } else {
                    op_data->length = block_count == 0U ? 0U : (uint32_t)(block_count - 1U) * PS1_MMCE_FS_BLOCK_SIZE + final_length;
                    fs_session.requested_bytes = op_data->length;
                    fs_start_operation(PS1_MMCE_FS_CMD_READ_FILE, FS_STAGE_READ_BLOCK, PS1_MMCE_FS_OP_READ);
                }
            }
        }
    } else if (phase == FS_PHASE_POLL) {
        if (fs_session.stage == FS_STAGE_READ_FOOTER) {
            fs_send_read_footer();
        } else {
            fs_poll_read_blocks();
        }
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
        fs_respond_busy();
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
            fs_respond_busy();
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
            fs_session_clear();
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
        uint16_t block_count = 0U;
        uint16_t final_length = 0U;
        respondOrNextCmd(0x00);
        receiveOrNextCmd(&handle);
        bool complete = fs_receive_u32(&offset) && fs_receive_u16(&block_count) && fs_receive_u16(&final_length);
        if (!complete || !ps1_card_active) {
            return;
        }
        uint32_t length = block_count == 0U ? 0U : (uint32_t)(block_count - 1U) * PS1_MMCE_FS_BLOCK_SIZE + final_length;
        if (!fs_read_length_valid(block_count, final_length) || length == 0U || length > UINT32_MAX - offset) {
            fs_send_stream_footer(PS1_MMCE_FS_RESULT_RANGE, 0U);
            return;
        }
        if (fs_session.command == PS1_MMCE_FS_CMD_READ_AT) {
            fs_session_clear();   /* a new READ_AT replaces an unfinished one */
        }
        if (fs_session.stage != FS_STAGE_NONE || !ps1_mmce_fs_is_ready()) {
            fs_send_stream_footer(PS1_MMCE_FS_RESULT_INTERNAL, 0U);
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
            fs_respond_busy();
        }
    } else if (phase == FS_PHASE_POLL) {
        if (fs_session.stage == FS_STAGE_READ_FOOTER) {
            fs_send_read_footer();
        } else {
            fs_poll_read_at_blocks();
        }
    }
}

/* READ_SECTORS: handle, LBA:u32, count:u16, format:u8, then the READ_FILE
   stream (polled through fs_cmd_read). */
static void __time_critical_func(fs_cmd_read_sectors)(fs_command_phase_t phase) {
    if (phase == FS_PHASE_PARAMETERS) {
        ps1_mmce_fs_op_data_t* op_data = fs_prepare_operation();
        if (op_data == NULL) {
            fs_send_stream_footer(PS1_MMCE_FS_RESULT_INTERNAL, 0U);
        } else {
            respondOrNextCmd(0x00);
            receiveOrNextCmd(&op_data->handle);
            uint32_t lba = 0U;
            uint16_t count = 0U;
            uint8_t format = 0xFFU;
            bool complete = fs_receive_u32(&lba) && fs_receive_u16(&count);
            if (complete && ps1_card_active) {
                respondOrNextCmd(0x00);
                receiveOrNextCmd(&format);
            }
            if (complete && ps1_card_active) {
                uint16_t size = ps1_mmce_fs_disc_format_size(format);
                uint32_t bytes = (uint32_t)count * size;
                if (!size) {
                    fs_send_stream_footer(PS1_MMCE_FS_RESULT_INVALID, 0U);
                } else if (!count || bytes > PS1_MMCE_FS_MAX_READ_TRANSFER) {
                    fs_send_stream_footer(PS1_MMCE_FS_RESULT_RANGE, 0U);
                } else {
                    op_data->offset = (int64_t)lba;
                    op_data->flags = format;
                    op_data->length = bytes;
                    fs_session.requested_bytes = bytes;
                    fs_start_operation(PS1_MMCE_FS_CMD_READ_FILE, FS_STAGE_READ_BLOCK, PS1_MMCE_FS_OP_READ_SECTORS);
                }
            }
        }
    } else {
        fs_cmd_read(phase);
    }
}

/* ---- READ_SECTORS_BURST (doc/ps1-mmce-burst.md) ----
 * handle, LBA:u32, count:u16, clock:u4 format:u4, piece:u16, skip:u8
 * READ_NEXT_BURST: ahead:u4 skip:u4 (the last request again, that many sectors
 * further)
 *
 * Complete in itself: no session, no POLL. BUSY, a bad checksum and an
 * interrupted transfer are all answered by the client with another request for
 * what it still needs; Core 0 keeps those sectors ready. */
#define MMCE_FS_BURST_FIRST_US 200U /* the client can do something else meanwhile */
/* Two readers that ask in turn for different things would load over each other's sectors for ever.
   So a request waits for its sectors if another one is still unanswered, or came in between. */
#define MMCE_FS_BURST_TURN_US  4000U
static uint32_t fs_burst_unanswered; /* what was answered BUSY and not asked for again, 0: nothing */
static uint8_t fs_burst_others;      /* other requests served since */
static struct {
    uint32_t lba;
    uint16_t count, piece;
    uint8_t handle, format;
} fs_burst_asked; /* the last request */

/* All pieces of one sector from `skip` on. False: the selection ended. zeros:
   from this piece on nothing but zero bytes, 255: send them all the same. */
static bool __time_critical_func(fs_send_burst_sector)(const uint8_t* frame, uint16_t size, uint16_t piece, uint8_t skip,
                                                       uint8_t clock, uint8_t zeros, uint32_t* sent) {
    ps1_memory_card_backend_t* backend = ps1_card_backend_get();
    const uint32_t zeros_end = (uint32_t)ps1_mmce_fs_disc_burst_zeros_end(size, piece) * piece;
    for (uint32_t at = (uint32_t)skip * piece; at < size; at += piece) {
        uint32_t length = size - at < piece ? size - at : piece;
        uint8_t _;
        if (!ps1_card_active) {
            return false;
        }
        /* Never the first answer: the sums of a piece before it tell the client whose zeros these are. */
        if (at >= (uint32_t)zeros * piece && at < zeros_end && *sent != 0U) {
            backend->respond(MMCE_FS_STREAM_ZEROS);
            if (backend->recv_mc(&_) != PS1_RECEIVE_OK) {
                return false;
            }
            *sent += zeros_end - at;
            at = zeros_end - piece;
            continue;
        }
        backend->respond(MMCE_FS_STREAM_BLOCK_READY);
        if (backend->recv_mc(&_) != PS1_RECEIVE_OK || !ps1_card_active ||
            !backend->burst_arm(frame + (at / piece) * (piece + 8U), length + 8U, clock) || !backend->burst_wait()) {
            return false;
        }
        *sent += length;
    }
    return true;
}

static void __time_critical_func(fs_cmd_read_sectors_burst)(bool next) {
    uint8_t skip = 0U;
    uint32_t sent = 0U;
    if (!next) {
        respondOrNextCmd(0x00);
        receiveOrNextCmd(&fs_burst_asked.handle);
        if (!fs_receive_u32(&fs_burst_asked.lba) || !fs_receive_u16(&fs_burst_asked.count)) {
            return;
        }
        respondOrNextCmd(0x00);
        receiveOrNextCmd(&fs_burst_asked.format);
        if (!fs_receive_u16(&fs_burst_asked.piece)) {
            return;
        }
    }
    respondOrNextCmd(0x00);
    receiveOrNextCmd(&skip);
    if (next) {
        fs_burst_asked.lba += skip >> 4;
        skip &= 15U;
    }
    uint32_t lba = fs_burst_asked.lba;
    uint16_t count = fs_burst_asked.count, piece = fs_burst_asked.piece;
    uint8_t handle = fs_burst_asked.handle, format = fs_burst_asked.format;

    uint8_t clock = format >> 4;
    bool send_zeros = !(format & PS1_MMCE_FS_BURST_ZEROS);
    format &= 15U & ~PS1_MMCE_FS_BURST_ZEROS;
    uint16_t size = ps1_mmce_fs_disc_format_size(format);
    ps1_mmce_fs_result_t result = PS1_MMCE_FS_RESULT_OK;
    if (clock != 0U && clock != PS1_BURST_SLOW && clock < (PS1_BURST_SLOW | PS1_BURST_FALLING)) {
        size = 0U;
    }
    if (size == 0U || (piece & 3U) != 0U || piece < PS1_MMCE_FS_DISC_BURST_MIN) {
        result = PS1_MMCE_FS_RESULT_INVALID;
    } else if (count == 0U || lba > UINT32_MAX - count || (uint32_t)skip * piece >= size) {
        result = PS1_MMCE_FS_RESULT_RANGE;
    } else if (!ps1_mmce_fs_is_ready()) {
        fs_respond_busy();   /* another operation runs, handles may change */
        return;
    } else if (!ps1_mmce_fs_is_disc_handle(handle)) {
        result = PS1_MMCE_FS_RESULT_BAD_HANDLE;
    }
    if (result == PS1_MMCE_FS_RESULT_OK) {
        ps1_mmce_fs_disc_burst_request(handle, lba, format, piece);
    }
    uint32_t asked = ~(lba ^ (uint32_t)format << 28 ^ (uint32_t)piece << 16);
    bool in_turn = fs_burst_unanswered != 0U && (fs_burst_unanswered != asked || fs_burst_others != 0U);
    uint32_t patience = in_turn ? MMCE_FS_BURST_TURN_US : MMCE_FS_BURST_FIRST_US;
    for (; count != 0U && result == PS1_MMCE_FS_RESULT_OK; --count, ++lba) {
        const uint8_t* frame = NULL;
        uint8_t zeros = 255U;
        ps1_mmce_fs_disc_burst_state_t state;
        ps1_mmce_fs_disc_burst_advance(lba);
        uint64_t deadline = time_us_64() + patience;
        do {
            state = ps1_mmce_fs_disc_burst_frame(lba, &frame, &zeros, &result);
        } while (state == PS1_MMCE_FS_DISC_BURST_LOADING && ps1_card_active && time_us_64() < deadline);
        if (sent == 0U) {
            if (state == PS1_MMCE_FS_DISC_BURST_LOADING) {
                fs_burst_unanswered = asked;
                fs_burst_others = 0U;
            } else if (fs_burst_unanswered == asked || ++fs_burst_others >= 2U) {
                fs_burst_unanswered = 0U; /* a reader that gave up does not count for long */
            }
        }
        if (state == PS1_MMCE_FS_DISC_BURST_LOADING) {
            fs_respond_busy();
            return;
        }
        if (state == PS1_MMCE_FS_DISC_BURST_READY &&
            !fs_send_burst_sector(frame, size, piece, skip, clock, send_zeros ? 255U : zeros, &sent)) {
            return;
        }
        skip = 0U;
        patience = MMCE_FS_READ_LOOKAHEAD_US;
    }
    fs_send_stream_footer(result, sent);
}

/* GET_TOC: answered from the mounted map in this selection (no stage). */
static void __time_critical_func(fs_cmd_get_toc)(void) {
    uint8_t handle = 0xFFU, track = 0U, a = 0U, b = 0U, _;
    uint32_t lba = 0U;
    respondOrNextCmd(0x00);
    receiveOrNextCmd(&handle);
    respondOrNextCmd(0x00);
    receiveOrNextCmd(&track);
    ps1_mmce_fs_result_t result = PS1_MMCE_FS_RESULT_INTERNAL;
    if (fs_session.stage == FS_STAGE_NONE && ps1_mmce_fs_is_ready()) {
        result = ps1_mmce_fs_is_disc_handle(handle) ? ps1_mmce_fs_disc_toc(track, &a, &b, &lba)
                                                    : PS1_MMCE_FS_RESULT_BAD_HANDLE;
    }
    if (result != PS1_MMCE_FS_RESULT_OK) {
        a = b = 0U;
        lba = 0U;
    }
    uint8_t frame[7] = {(uint8_t)result, a, b, (uint8_t)(lba >> 24), (uint8_t)(lba >> 16), (uint8_t)(lba >> 8), (uint8_t)lba};
    for (unsigned i = 0U; i < sizeof(frame); ++i) {
        respondOrNextCmd(frame[i]);
        receiveOrNextCmd(&_);
    }
    respondOrNextCmd(0xFF);
}

/* GET_SUBQ: one override entry of the mounted disc, answered in this
   selection like GET_TOC: result, LBA:u32, Q[10], flags, count:u16 (BE). */
static void __time_critical_func(fs_cmd_get_subq)(void) {
    uint8_t handle = 0xFFU, hi = 0U, lo = 0U, flags = 0U, _;
    uint8_t q[10] = {0};
    uint32_t lba = 0U;
    uint16_t count = 0U;
    respondOrNextCmd(0x00);
    receiveOrNextCmd(&handle);
    respondOrNextCmd(0x00);
    receiveOrNextCmd(&hi);
    respondOrNextCmd(0x00);
    receiveOrNextCmd(&lo);
    ps1_mmce_fs_result_t result = PS1_MMCE_FS_RESULT_INTERNAL;
    if (fs_session.stage == FS_STAGE_NONE && ps1_mmce_fs_is_ready()) {
        result = ps1_mmce_fs_is_disc_handle(handle)
                     ? ps1_mmce_fs_disc_subq((uint16_t)(hi << 8 | lo), &lba, q, &flags, &count)
                     : PS1_MMCE_FS_RESULT_BAD_HANDLE;
    }
    if (result != PS1_MMCE_FS_RESULT_OK) {
        lba = 0U;
        flags = 0U;
        memset(q, 0, sizeof(q));
    }
    uint8_t frame[18] = {(uint8_t)result, (uint8_t)(lba >> 24), (uint8_t)(lba >> 16), (uint8_t)(lba >> 8), (uint8_t)lba};
    memcpy(frame + 5, q, 10U);
    frame[15] = flags;
    frame[16] = (uint8_t)(count >> 8);
    frame[17] = (uint8_t)count;
    for (unsigned i = 0U; i < sizeof(frame); ++i) {
        respondOrNextCmd(frame[i]);
        receiveOrNextCmd(&_);
    }
    respondOrNextCmd(0xFF);
}

/* GET_SUBQ_AT: the override for one LBA as the 8 CdlGetlocP bytes (track,
   index, relative M S F, absolute M S F; zero unless OK), so the console
   receives it straight into the command's result. Unlike GET_SUBQ it does not
   need an idle session: the resident asks during its GetlocP answer, maybe
   between a staged read's BUSY and POLL, and the lookup touches only the table
   filled at mount. */
static void __time_critical_func(fs_cmd_get_subq_at)(void) {
    uint8_t handle = 0xFFU, b[4] = {0}, flags = 0U, _;
    uint8_t q[10] = {0};
    uint16_t count = 0U;
    respondOrNextCmd(0x00);
    receiveOrNextCmd(&handle);
    for (unsigned i = 0U; i < 4U; ++i) {
        respondOrNextCmd(0x00);
        receiveOrNextCmd(&b[i]);
    }
    uint32_t lba = (uint32_t)b[0] << 24 | (uint32_t)b[1] << 16 | (uint32_t)b[2] << 8 | b[3];
    ps1_mmce_fs_result_t result = ps1_mmce_fs_is_disc_handle(handle)
                                      ? ps1_mmce_fs_disc_subq_at(lba, q, &flags, &count)
                                      : PS1_MMCE_FS_RESULT_BAD_HANDLE;
    uint8_t frame[9] = {(uint8_t)result};
    if (result == PS1_MMCE_FS_RESULT_OK) {
        memcpy(frame + 1, q + 1, 5U);   /* track, index, relative M S F */
        memcpy(frame + 6, q + 7, 3U);   /* absolute M S F */
    }
    for (unsigned i = 0U; i < sizeof(frame); ++i) {
        respondOrNextCmd(frame[i]);
        receiveOrNextCmd(&_);
    }
    respondOrNextCmd(0xFF);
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
    fs_session_clear();
    fs_send_stream_footer(result, count);
}

static void __time_critical_func(fs_receive_write_block)(ps1_mmce_fs_op_data_t* op_data, uint16_t expected_bytes, bool* complete,
                                                         ps1_mmce_fs_result_t* result) {
    uint8_t _;
    uint8_t sequence_high = 0U, sequence_low = 0U;
    uint8_t length_high = 0U, length_low = 0U;
    *complete = false;
    *result = PS1_MMCE_FS_RESULT_OK;
    /* Drain the client's status slot before receiving the block header. */
    respondOrNextCmd(MMCE_FS_STREAM_BLOCK_READY);
    receiveOrNextCmd(&_);
    respondOrNextCmd(0x00);
    receiveOrNextCmd(&sequence_high);
    respondOrNextCmd(0x00);
    receiveOrNextCmd(&sequence_low);
    respondOrNextCmd(0x00);
    receiveOrNextCmd(&length_high);
    respondOrNextCmd(0x00);
    receiveOrNextCmd(&length_low);
    uint16_t sequence = ((uint16_t)sequence_high << 8U) | sequence_low;
    uint16_t block_length = ((uint16_t)length_high << 8U) | length_low;
    if (sequence != fs_session.block_sequence || block_length != expected_bytes) {
        *result = PS1_MMCE_FS_RESULT_INVALID;
    } else {
        for (uint16_t index = 0U; index < block_length; ++index) {
            respondOrNextCmd(0x00);
            receiveOrNextCmd(&op_data->buffer[0][index]);
        }
    }
    *complete = true;
}

static void __time_critical_func(fs_poll_write_block)(void) {
    if (!ps1_mmce_fs_is_ready()) {
        fs_respond_busy();
    } else {
        ps1_mmce_fs_op_data_t* op_data = ps1_mmce_fs_get_op_data();
        ps1_mmce_fs_result_t result = fs_consume_write_completion(op_data);
        uint32_t remaining_bytes = fs_session.requested_bytes - fs_session.bytes_transferred;
        if (result != PS1_MMCE_FS_RESULT_OK || remaining_bytes == 0U) {
            fs_finish_write(result);
        } else {
            uint16_t block_length = remaining_bytes > PS1_MMCE_FS_BLOCK_SIZE ? PS1_MMCE_FS_BLOCK_SIZE : (uint16_t)remaining_bytes;
            bool complete = false;
            fs_receive_write_block(op_data, block_length, &complete, &result);
            if (complete && result != PS1_MMCE_FS_RESULT_OK) {
                fs_finish_write(result);
            } else if (complete && ps1_card_active) {
                fs_session.pending_write_bytes = block_length;
                op_data->buffer_length[0] = block_length;
                ps1_mmce_fs_signal_operation(PS1_MMCE_FS_OP_WRITE);
                fs_session.block_sequence++;
                fs_respond_busy();
            }
        }
    }
}

static void __time_critical_func(fs_cmd_write)(fs_command_phase_t phase) {
    if (phase == FS_PHASE_PARAMETERS) {
        ps1_mmce_fs_op_data_t* op_data = fs_prepare_operation();
        if (op_data == NULL) {
            fs_send_stream_footer(PS1_MMCE_FS_RESULT_INTERNAL, 0U);
        } else {
            respondOrNextCmd(0x00);
            receiveOrNextCmd(&op_data->handle);
            uint32_t requested_bytes = 0U;
            bool complete = fs_receive_u32(&requested_bytes);
            if (complete && ps1_card_active) {
                if (requested_bytes > PS1_MMCE_FS_MAX_TRANSFER) {
                    fs_send_stream_footer(PS1_MMCE_FS_RESULT_RANGE, 0U);
                } else {
                    op_data->length = requested_bytes;
                    fs_session.requested_bytes = requested_bytes;
                    /* Buffer 0 is empty: the first worker run only validates access. */
                    fs_start_operation(PS1_MMCE_FS_CMD_WRITE_FILE, FS_STAGE_WRITE_BLOCK, PS1_MMCE_FS_OP_WRITE);
                }
            }
        }
    } else if (phase == FS_PHASE_POLL) {
        fs_poll_write_block();
    }
}

static void __time_critical_func(fs_poll_seek)(void) {
    uint8_t _;
    if (!ps1_mmce_fs_is_ready()) {
        fs_respond_busy();
    } else {
        ps1_mmce_fs_op_data_t* op_data = ps1_mmce_fs_get_op_data();
        ps1_mmce_fs_result_t result = (ps1_mmce_fs_result_t)op_data->result;
        uint64_t position = result == PS1_MMCE_FS_RESULT_OK ? op_data->position : 0U;
        fs_session_clear();
        respondOrNextCmd((uint8_t)result);
        receiveOrNextCmd(&_);
        for (unsigned index = 0U; index < 8U; ++index) {
            respondOrNextCmd((uint8_t)(position >> (56U - 8U * index)));
            receiveOrNextCmd(&_);
        }
        respondOrNextCmd(0xFF);
    }
}

static void __time_critical_func(fs_cmd_seek)(fs_command_phase_t phase) {
    if (phase == FS_PHASE_PARAMETERS) {
        ps1_mmce_fs_op_data_t* op_data = fs_prepare_operation();
        if (op_data == NULL) {
            fs_send_result_frame(PS1_MMCE_FS_RESULT_INTERNAL);
        } else {
            respondOrNextCmd(0x00);
            receiveOrNextCmd(&op_data->handle);
            uint64_t offset = 0U;
            if (fs_receive_u64(&offset)) {
                respondOrNextCmd(0x00);
                receiveOrNextCmd(&op_data->whence);
                if (ps1_card_active) {
                    /* Decode two's complement without an out-of-range unsigned cast. */
                    op_data->offset = offset <= INT64_MAX ? (int64_t)offset : -(int64_t)(~offset) - 1;
                    fs_start_operation(PS1_MMCE_FS_CMD_SEEK_FILE, FS_STAGE_RESULT, PS1_MMCE_FS_OP_SEEK_FILE);
                }
            }
        }
    } else if (phase == FS_PHASE_POLL) {
        fs_poll_seek();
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
    if (phase == FS_PHASE_PARAMETERS) {
        ps1_mmce_fs_op_data_t* op_data = fs_prepare_operation();
        if (op_data == NULL) {
            fs_send_result_frame(PS1_MMCE_FS_RESULT_INTERNAL);
        } else {
            bool complete = false;
            bool payload_omitted = false;
            ps1_mmce_fs_result_t result = PS1_MMCE_FS_RESULT_OK;
            fs_receive_path(op_data->path[0], false, &complete, &result, &payload_omitted);
            if (complete && ps1_card_active) {
                if (result != PS1_MMCE_FS_RESULT_OK) {
                    fs_send_result_frame(result);
                } else {
                    fs_start_operation(command, FS_STAGE_RESULT, fs_path_operation(command));
                }
            }
        }
    } else if (phase == FS_PHASE_POLL) {
        fs_poll_status_result();
    }
}

/* Receive both paths before reporting validation errors, except when an
   invalid source length tells the client to omit the remaining payload. */
static void __time_critical_func(fs_receive_rename_paths)(ps1_mmce_fs_op_data_t* op_data, bool* complete, ps1_mmce_fs_result_t* result) {
    bool payload_omitted = false;
    ps1_mmce_fs_result_t source_result = PS1_MMCE_FS_RESULT_OK;
    ps1_mmce_fs_result_t destination_result = PS1_MMCE_FS_RESULT_OK;
    fs_receive_path(op_data->path[0], false, complete, &source_result, &payload_omitted);
    if (*complete && ps1_card_active && !payload_omitted) {
        fs_receive_path(op_data->path[1], false, complete, &destination_result, &payload_omitted);
    }
    *result = source_result != PS1_MMCE_FS_RESULT_OK ? source_result : destination_result;
}

static void __time_critical_func(fs_cmd_rename)(fs_command_phase_t phase) {
    if (phase == FS_PHASE_PARAMETERS) {
        ps1_mmce_fs_op_data_t* op_data = fs_prepare_operation();
        if (op_data == NULL) {
            fs_send_result_frame(PS1_MMCE_FS_RESULT_INTERNAL);
        } else {
            bool complete = false;
            ps1_mmce_fs_result_t result = PS1_MMCE_FS_RESULT_OK;
            fs_receive_rename_paths(op_data, &complete, &result);
            if (complete && ps1_card_active) {
                if (result != PS1_MMCE_FS_RESULT_OK) {
                    fs_send_result_frame(result);
                } else {
                    fs_start_operation(PS1_MMCE_FS_CMD_RENAME, FS_STAGE_RESULT, PS1_MMCE_FS_OP_RENAME);
                }
            }
        }
    } else if (phase == FS_PHASE_POLL) {
        fs_poll_status_result();
    }
}

static void __time_critical_func(fs_send_directory_entry)(ps1_mmce_fs_op_data_t* op_data, bool* complete) {
    uint8_t _;
    *complete = false;
    respondOrNextCmd(op_data->entry_type);    receiveOrNextCmd(&_);
    for (unsigned index = 0U; index < 8U; ++index) {
        respondOrNextCmd((uint8_t)(op_data->entry_size >> (56U - 8U * index)));
        receiveOrNextCmd(&_);
    }
    respondOrNextCmd((uint8_t)(op_data->name_length >> 8U));
    receiveOrNextCmd(&_);
    respondOrNextCmd((uint8_t)op_data->name_length);
    receiveOrNextCmd(&_);
    for (uint16_t index = 0U; index < op_data->name_length; ++index) {
        respondOrNextCmd((uint8_t)op_data->name[index]);
        receiveOrNextCmd(&_);
    }
    *complete = true;
}

static void __time_critical_func(fs_poll_read_dir)(void) {
    uint8_t _;
    if (!ps1_mmce_fs_is_ready()) {
        fs_respond_busy();
    } else {
        ps1_mmce_fs_op_data_t* op_data = ps1_mmce_fs_get_op_data();
        ps1_mmce_fs_result_t result = (ps1_mmce_fs_result_t)op_data->result;
        respondOrNextCmd((uint8_t)result);
        receiveOrNextCmd(&_);
        if (result == PS1_MMCE_FS_RESULT_OK) {
            bool complete = false;
            fs_send_directory_entry(op_data, &complete);
            if (complete) {
                fs_session_clear();
                if (ps1_card_active) {
                    /* Next entry requires fresh READ_DIR params, never prefetch here. */
                    fs_respond_busy();
                }
            }
        } else {
            fs_session_clear();
            respondOrNextCmd(0xFF);
        }
    }
}

static void __time_critical_func(fs_cmd_read_dir)(fs_command_phase_t phase) {
    if (phase == FS_PHASE_PARAMETERS) {
        ps1_mmce_fs_op_data_t* op_data = fs_prepare_operation();
        if (op_data == NULL) {
            fs_send_result_frame(PS1_MMCE_FS_RESULT_INTERNAL);
        } else {
            respondOrNextCmd(0x00);
            receiveOrNextCmd(&op_data->handle);
            if (ps1_card_active) {
                fs_start_operation(PS1_MMCE_FS_CMD_READ_DIR, FS_STAGE_RESULT, PS1_MMCE_FS_OP_READ_DIR);
            }
        }
    } else if (phase == FS_PHASE_POLL) {
        fs_poll_read_dir();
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
        case PS1_MMCE_FS_CMD_CLOSE_ALL: fs_cmd_close(command, phase); break;
        case PS1_MMCE_FS_CMD_READ_FILE: fs_cmd_read(phase); break;
        case PS1_MMCE_FS_CMD_WRITE_FILE: fs_cmd_write(phase); break;
        case PS1_MMCE_FS_CMD_SEEK_FILE: fs_cmd_seek(phase); break;
        case PS1_MMCE_FS_CMD_REMOVE_FILE:
        case PS1_MMCE_FS_CMD_CREATE_DIR:
        case PS1_MMCE_FS_CMD_REMOVE_DIR: fs_cmd_path(command, phase); break;
        case PS1_MMCE_FS_CMD_RENAME: fs_cmd_rename(phase); break;
        case PS1_MMCE_FS_CMD_READ_DIR: fs_cmd_read_dir(phase); break;
        case PS1_MMCE_FS_CMD_OPEN_DISC: fs_cmd_open(command, phase); break;
        case PS1_MMCE_FS_CMD_CLOSE_DISC: fs_cmd_close(command, phase); break;
        case PS1_MMCE_FS_CMD_READ_SECTORS: fs_cmd_read_sectors(phase); break;
        case PS1_MMCE_FS_CMD_GET_TOC: fs_cmd_get_toc(); break;
        case PS1_MMCE_FS_CMD_GET_SUBQ: fs_cmd_get_subq(); break;
        case PS1_MMCE_FS_CMD_OPEN_DISC_BLOB: fs_cmd_open(command, phase); break;
        case PS1_MMCE_FS_CMD_GET_SUBQ_AT: fs_cmd_get_subq_at(); break;
        case PS1_MMCE_FS_CMD_READ_AT: fs_cmd_read_at(phase); break;
        case PS1_MMCE_FS_CMD_READ_SECTORS_BURST:
        case PS1_MMCE_FS_CMD_READ_NEXT_BURST: fs_cmd_read_sectors_burst(command == PS1_MMCE_FS_CMD_READ_NEXT_BURST); break;
        case PS1_MMCE_FS_CMD_SET_DISC_OVERLAY: fs_cmd_set_overlay(phase); break;
        case PS1_MMCE_FS_CMD_CHANGE_DISC: fs_cmd_change_disc(phase); break;
        default:
            fs_session_clear();
            fs_send_result_frame(PS1_MMCE_FS_RESULT_INTERNAL);
            break;
    }
}

static void __time_critical_func(fs_cmd_poll)(void) {
    uint8_t _;
    if (fs_session.stage == FS_STAGE_NONE) {
        fs_send_result_frame(PS1_MMCE_FS_RESULT_INVALID);
    } else {
        respondOrNextCmd(0x00);
        receiveOrNextCmd(&_);
        if (!ps1_card_active) {
            fs_session_clear();
        } else {
            fs_dispatch_command(fs_session.command, FS_PHASE_POLL);
        }
    }
}

void __time_critical_func(ps1_mmce_fs_command)(void) {
    uint8_t subcommand = 0xFFU;
    uint8_t _;
    respondOrNextCmd(0x5A);
    receiveOrNextCmd(&subcommand);
    if (subcommand == PS1_MMCE_FS_CMD_ABORT) {
        /* Repeated ABORT polls one cancellation; it must not cancel the next op. */
        if (fs_session.stage != FS_STAGE_NONE || !fs_abort_issued) {
            ps1_mmce_fs_commands_abort();
        }
        if (!ps1_mmce_fs_is_ready()) {
            fs_respond_busy();
        } else {
            respondOrNextCmd(0xFF);
        }
    } else {
        fs_abort_issued = false;
        if (subcommand > PS1_MMCE_FS_CMD_CHANGE_DISC ||
            ((subcommand == PS1_MMCE_FS_CMD_READ_SECTORS_BURST || subcommand == PS1_MMCE_FS_CMD_READ_NEXT_BURST) &&
             ps1_card_backend_get()->burst_arm == NULL)) {
            /* Invalid command */
            ps1_mmce_fs_commands_abort();
            respondOrNextCmd(0xFF);
        } else {
            respondOrNextCmd(0x00);
            receiveOrNextCmd(&_);
            if (_ == PS1_MMCE_FS_FAST_ACK_REQUEST) {
                ps1_card_backend_get()->mmce_fast_ack();
            }
            if (subcommand == PS1_MMCE_FS_CMD_POLL) {
                /* Polling command from previous call */
                fs_cmd_poll();
            } else {
                fs_dispatch_command((ps1_mmce_fs_command_t)subcommand, FS_PHASE_PARAMETERS);
            }
        }
    }
}
