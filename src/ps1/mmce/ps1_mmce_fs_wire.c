#include "ps1_mmce_fs_wire.h"

#include <string.h>

#include "pico.h"
#include "ps1/card_emu/ps1_card_backend.h"
#include "ps1/card_emu/ps1_memory_card.h"

fs_session_t ps1_fs_session;

bool __time_critical_func(ps1_fs_wire_respond)(uint8_t response) {
    if (!ps1_card_active) {
        return false;
    }
    ps1_card_backend_get()->respond(response);
    return true;
}

bool __time_critical_func(ps1_fs_wire_exchange)(uint8_t response, uint8_t* received) {
    return ps1_fs_wire_respond(response) && ps1_card_backend_get()->recv_mc(received) == PS1_RECEIVE_OK && ps1_card_active;
}

bool __time_critical_func(ps1_fs_wire_receive)(void* bytes, size_t length) {
    uint8_t* next = bytes;
    for (; length != 0U; --length) {
        if (!ps1_fs_wire_exchange(0x00, next++)) {
            return false;
        }
    }
    return true;
}

bool __time_critical_func(ps1_fs_wire_send)(const void* bytes, size_t length) {
    const uint8_t* next = bytes;
    uint8_t ignored;
    for (; length != 0U; --length) {
        if (!ps1_fs_wire_exchange(*next++, &ignored)) {
            return false;
        }
    }
    return true;
}

bool __time_critical_func(ps1_fs_wire_receive_number)(uint32_t* value, unsigned bytes) {
    uint8_t received[4];
    if (!ps1_fs_wire_receive(received, bytes)) {
        return false;
    }
    uint32_t number = 0U;
    for (unsigned index = 0U; index < bytes; ++index) {
        number = number << 8U | received[index];
    }
    *value = number;
    return true;
}

uint8_t* __time_critical_func(ps1_fs_wire_put)(uint8_t* output, uint64_t value, unsigned bytes) {
    for (unsigned index = bytes; index != 0U; --index) {
        output[index - 1U] = (uint8_t)value;
        value >>= 8U;
    }
    return output + bytes;
}

void __time_critical_func(ps1_fs_send_frame)(const void* bytes, size_t length) {
    if (ps1_fs_wire_send(bytes, length)) {
        ps1_fs_wire_respond(0xFF);
    }
}

void __time_critical_func(ps1_fs_send_busy)(void) {
    const uint8_t busy = MMCE_FS_STATUS_BUSY;
    ps1_fs_send_frame(&busy, 1U);
}

void __time_critical_func(ps1_fs_send_result)(ps1_mmce_fs_result_t result) {
    const uint8_t frame = (uint8_t)result;
    ps1_fs_send_frame(&frame, 1U);
}

void __time_critical_func(ps1_fs_send_open_result)(ps1_mmce_fs_result_t result, uint8_t handle) {
    const uint8_t frame[2] = {(uint8_t)result, result == PS1_MMCE_FS_RESULT_OK ? handle : 0xFFU};
    if (!ps1_fs_wire_send(frame, sizeof(frame))) {
        return;
    }
    if (result == PS1_MMCE_FS_RESULT_OK) {
        ps1_mmce_fs_mark_handle_delivered(handle); /* the client has it now, whatever happens to the last byte */
    }
    ps1_fs_wire_respond(0xFF);
}

void __time_critical_func(ps1_fs_send_stream_footer)(ps1_mmce_fs_result_t result, uint32_t count) {
    uint8_t frame[6] = {MMCE_FS_STREAM_COMPLETE, (uint8_t)result};
    ps1_fs_wire_put(frame + 2, count, 4U);
    ps1_fs_send_frame(frame, sizeof(frame));
}

void __time_critical_func(ps1_fs_session_clear)(void) {
    memset(&ps1_fs_session, 0, sizeof(ps1_fs_session));
}

ps1_mmce_fs_op_data_t* __time_critical_func(ps1_fs_prepare_operation)(void) {
    ps1_mmce_fs_op_data_t* op_data = NULL;
    if (ps1_fs_session.command == PS1_MMCE_FS_CMD_READ_AT) {
        ps1_fs_session_clear(); /* positionless; nothing to rewind */
    }
    /* The READ_AT ring shares op_data buffers (non-PSRAM) and file positions. */
    if (ps1_fs_session.stage == FS_STAGE_NONE && ps1_mmce_fs_is_ready() && ps1_mmce_fs_ra_quiesce()) {
        op_data = ps1_mmce_fs_get_op_data();
        memset(op_data, 0, sizeof(*op_data));
    }
    return op_data;
}

void __time_critical_func(ps1_fs_start_operation)(ps1_mmce_fs_command_t command, fs_session_stage_t stage,
                                                  ps1_mmce_fs_operation_t operation) {
    ps1_fs_session.command = command;
    ps1_fs_session.stage = stage;
    ps1_mmce_fs_signal_operation(operation);
    ps1_fs_send_busy();
}

void __time_critical_func(ps1_fs_poll_open_result)(void) {
    if (!ps1_mmce_fs_is_ready()) {
        ps1_fs_send_busy();
        return;
    }
    const ps1_mmce_fs_op_data_t* op_data = ps1_mmce_fs_get_op_data();
    ps1_fs_session_clear();
    ps1_fs_send_open_result((ps1_mmce_fs_result_t)op_data->result, op_data->handle);
}

void __time_critical_func(ps1_fs_poll_status_result)(void) {
    if (!ps1_mmce_fs_is_ready()) {
        ps1_fs_send_busy();
        return;
    }
    ps1_fs_session_clear();
    ps1_fs_send_result((ps1_mmce_fs_result_t)ps1_mmce_fs_get_op_data()->result);
}
