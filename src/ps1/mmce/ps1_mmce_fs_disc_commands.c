/* Core 1 side of the disc image commands (ps1-mmce/doc/ps1-mmce-disc.md). */
#include "ps1_mmce_fs_disc.h"
#include "ps1_mmce_fs_wire.h"

#include <string.h>

#include "pico.h"
#include "pico/time.h"
#include "ps1/card_emu/ps1_card_backend.h"
#include "ps1/card_emu/ps1_memory_card.h"

void __time_critical_func(ps1_fs_cmd_open_disc)(fs_command_phase_t phase) {
    if (phase == FS_PHASE_POLL) {
        ps1_fs_poll_open_result();
        return;
    }
    ps1_mmce_fs_op_data_t* op_data = ps1_fs_prepare_operation();
    ps1_mmce_fs_result_t result;
    bool payload_omitted;
    if (op_data == NULL) {
        ps1_fs_send_open_result(PS1_MMCE_FS_RESULT_INTERNAL, 0xFFU);
    } else if (ps1_fs_receive_path(op_data->path[0], false, &result, &payload_omitted)) {
        if (result != PS1_MMCE_FS_RESULT_OK) {
            ps1_fs_send_open_result(result, 0xFFU);
        } else {
            ps1_fs_start_operation(PS1_MMCE_FS_CMD_OPEN_DISC, FS_STAGE_RESULT, PS1_MMCE_FS_OP_OPEN_DISC);
        }
    }
}

/* disc handle, tag[4], access */
void __time_critical_func(ps1_fs_cmd_open_disc_blob)(fs_command_phase_t phase) {
    if (phase == FS_PHASE_POLL) {
        ps1_fs_poll_open_result();
        return;
    }
    ps1_mmce_fs_op_data_t* op_data = ps1_fs_prepare_operation();
    if (op_data == NULL) {
        ps1_fs_send_open_result(PS1_MMCE_FS_RESULT_INTERNAL, 0xFFU);
    } else if (ps1_fs_wire_receive(&op_data->handle, 1U) && ps1_fs_wire_receive(op_data->path[0], 4U) &&
               ps1_fs_wire_receive(&op_data->flags, 1U)) {
        ps1_fs_start_operation(PS1_MMCE_FS_CMD_OPEN_DISC_BLOB, FS_STAGE_RESULT, PS1_MMCE_FS_OP_OPEN_BLOB);
    }
}

/* disc handle, tag[4], guard:u32 */
void __time_critical_func(ps1_fs_cmd_set_disc_overlay)(fs_command_phase_t phase) {
    if (phase == FS_PHASE_POLL) {
        ps1_fs_poll_status_result();
        return;
    }
    ps1_mmce_fs_op_data_t* op_data = ps1_fs_prepare_operation();
    if (op_data == NULL) {
        ps1_fs_send_result(PS1_MMCE_FS_RESULT_INTERNAL);
    } else if (ps1_fs_wire_receive(&op_data->handle, 1U) && ps1_fs_wire_receive(op_data->path[0], 4U) &&
               ps1_fs_wire_receive_number(&op_data->length, 4U)) {
        ps1_fs_start_operation(PS1_MMCE_FS_CMD_SET_DISC_OVERLAY, FS_STAGE_RESULT, PS1_MMCE_FS_OP_SET_OVERLAY);
    }
}

/* disc handle, number */
void __time_critical_func(ps1_fs_cmd_change_disc)(fs_command_phase_t phase) {
    if (phase == FS_PHASE_POLL) {
        ps1_fs_poll_status_result();
        return;
    }
    ps1_mmce_fs_op_data_t* op_data = ps1_fs_prepare_operation();
    if (op_data == NULL) {
        ps1_fs_send_result(PS1_MMCE_FS_RESULT_INTERNAL);
    } else if (ps1_fs_wire_receive(&op_data->handle, 1U) && ps1_fs_wire_receive(&op_data->flags, 1U)) {
        ps1_fs_start_operation(PS1_MMCE_FS_CMD_CHANGE_DISC, FS_STAGE_RESULT, PS1_MMCE_FS_OP_CHANGE_DISC);
    }
}

/* handle, LBA:u32, count:u16, format:u8, then the READ_FILE stream. */
void __time_critical_func(ps1_fs_cmd_read_sectors)(void) {
    ps1_mmce_fs_op_data_t* op_data = ps1_fs_prepare_operation();
    uint32_t lba, count;
    if (op_data == NULL) {
        ps1_fs_send_stream_footer(PS1_MMCE_FS_RESULT_INTERNAL, 0U);
        return;
    }
    if (!ps1_fs_wire_receive(&op_data->handle, 1U) || !ps1_fs_wire_receive_number(&lba, 4U) ||
        !ps1_fs_wire_receive_number(&count, 2U) || !ps1_fs_wire_receive(&op_data->flags, 1U)) {
        return;
    }
    uint16_t size = ps1_mmce_fs_disc_format_size(op_data->flags);
    uint32_t bytes = count * size;
    if (size == 0U) {
        ps1_fs_send_stream_footer(PS1_MMCE_FS_RESULT_INVALID, 0U);
    } else if (count == 0U || bytes > PS1_MMCE_FS_MAX_READ_TRANSFER) {
        ps1_fs_send_stream_footer(PS1_MMCE_FS_RESULT_RANGE, 0U);
    } else {
        op_data->offset = (int64_t)lba;
        op_data->length = bytes;
        ps1_fs_session.requested_bytes = bytes;
        ps1_fs_start_operation(PS1_MMCE_FS_CMD_READ_FILE, FS_STAGE_READ_BLOCK, PS1_MMCE_FS_OP_READ_SECTORS);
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

/* The request of this selection, in fs_burst_asked with its first LBA. */
static bool __time_critical_func(fs_receive_burst_request)(bool next, uint8_t* skip) {
    uint32_t count, piece;
    if (next) {
        if (!ps1_fs_wire_receive(skip, 1U)) {
            return false;
        }
        fs_burst_asked.lba += *skip >> 4;
        *skip &= 15U;
        return true;
    }
    if (!ps1_fs_wire_receive(&fs_burst_asked.handle, 1U) || !ps1_fs_wire_receive_number(&fs_burst_asked.lba, 4U) ||
        !ps1_fs_wire_receive_number(&count, 2U)) {
        return false;
    }
    fs_burst_asked.count = (uint16_t)count;
    if (!ps1_fs_wire_receive(&fs_burst_asked.format, 1U) || !ps1_fs_wire_receive_number(&piece, 2U)) {
        return false;
    }
    fs_burst_asked.piece = (uint16_t)piece;
    return ps1_fs_wire_receive(skip, 1U);
}

/* size: bytes of a sector in the wanted format, 0: no such format */
static ps1_mmce_fs_result_t __time_critical_func(fs_check_burst_request)(uint16_t size, uint8_t clock, uint8_t skip) {
    const uint32_t piece = fs_burst_asked.piece;
    const bool clock_known = clock == 0U || clock == PS1_BURST_SLOW || clock >= (PS1_BURST_SLOW | PS1_BURST_FALLING);
    if (size == 0U || !clock_known || (piece & 3U) != 0U || piece < PS1_MMCE_FS_DISC_BURST_MIN) {
        return PS1_MMCE_FS_RESULT_INVALID;
    }
    if (fs_burst_asked.count == 0U || fs_burst_asked.lba > UINT32_MAX - fs_burst_asked.count || skip * piece >= size) {
        return PS1_MMCE_FS_RESULT_RANGE;
    }
    return PS1_MMCE_FS_RESULT_OK;
}

/* Turns between two readers, see MMCE_FS_BURST_TURN_US. asked: this request, never 0. */
static bool __time_critical_func(fs_burst_in_turn)(uint32_t asked) {
    return fs_burst_unanswered != 0U && (fs_burst_unanswered != asked || fs_burst_others != 0U);
}

static void __time_critical_func(fs_note_burst_turn)(uint32_t asked, bool busy) {
    if (busy) {
        fs_burst_unanswered = asked;
        fs_burst_others = 0U;
    } else if (fs_burst_unanswered == asked || ++fs_burst_others >= 2U) {
        fs_burst_unanswered = 0U; /* a reader that gave up does not count for long */
    }
}

void __time_critical_func(ps1_fs_cmd_read_sectors_burst)(bool next) {
    uint8_t skip;
    if (!fs_receive_burst_request(next, &skip)) {
        return;
    }
    const uint16_t piece = fs_burst_asked.piece;
    const uint8_t clock = fs_burst_asked.format >> 4;
    const bool send_zeros = !(fs_burst_asked.format & PS1_MMCE_FS_BURST_ZEROS);
    const uint8_t format = fs_burst_asked.format & 15U & ~PS1_MMCE_FS_BURST_ZEROS;
    const uint16_t size = ps1_mmce_fs_disc_format_size(format);
    uint32_t lba = fs_burst_asked.lba;
    ps1_mmce_fs_result_t result = fs_check_burst_request(size, clock, skip);
    if (result == PS1_MMCE_FS_RESULT_OK) {
        if (!ps1_mmce_fs_is_ready()) {
            ps1_fs_send_busy(); /* another operation runs, handles may change */
            return;
        }
        if (ps1_mmce_fs_is_disc_handle(fs_burst_asked.handle)) {
            ps1_mmce_fs_disc_burst_request(fs_burst_asked.handle, lba, format, piece);
        } else {
            result = PS1_MMCE_FS_RESULT_BAD_HANDLE;
        }
    }

    const uint32_t asked = ~(lba ^ (uint32_t)format << 28 ^ (uint32_t)piece << 16);
    uint32_t patience = fs_burst_in_turn(asked) ? MMCE_FS_BURST_TURN_US : MMCE_FS_BURST_FIRST_US;
    uint32_t sent = 0U;
    for (uint16_t left = fs_burst_asked.count; left != 0U && result == PS1_MMCE_FS_RESULT_OK; --left, ++lba) {
        const uint8_t* frame = NULL;
        uint8_t zeros = 255U;
        ps1_mmce_fs_disc_burst_state_t state;
        ps1_mmce_fs_disc_burst_advance(lba);
        uint64_t deadline = time_us_64() + patience;
        do {
            state = ps1_mmce_fs_disc_burst_frame(lba, &frame, &zeros, &result);
        } while (state == PS1_MMCE_FS_DISC_BURST_LOADING && ps1_card_active && time_us_64() < deadline);
        if (sent == 0U) {
            fs_note_burst_turn(asked, state == PS1_MMCE_FS_DISC_BURST_LOADING);
        }
        if (state == PS1_MMCE_FS_DISC_BURST_LOADING) {
            ps1_fs_send_busy();
            return;
        }
        if (state == PS1_MMCE_FS_DISC_BURST_READY &&
            !fs_send_burst_sector(frame, size, piece, skip, clock, send_zeros ? 255U : zeros, &sent)) {
            return;
        }
        skip = 0U;
        patience = MMCE_FS_READ_LOOKAHEAD_US;
    }
    ps1_fs_send_stream_footer(result, sent);
}

/* ---- Small tables of the mounted disc, answered in the same selection ---- */

static inline bool fs_tables_ready(void) {
    return ps1_fs_session.stage == FS_STAGE_NONE && ps1_mmce_fs_is_ready();
}

/* handle, track -> result, a, b, LBA:u32 (zero unless OK) */
void __time_critical_func(ps1_fs_cmd_get_toc)(void) {
    uint8_t asked[2];
    if (!ps1_fs_wire_receive(asked, sizeof(asked))) {
        return;
    }
    uint8_t frame[7] = {0};
    uint32_t lba = 0U;
    ps1_mmce_fs_result_t result = PS1_MMCE_FS_RESULT_INTERNAL;
    if (fs_tables_ready()) {
        result = ps1_mmce_fs_is_disc_handle(asked[0]) ? ps1_mmce_fs_disc_toc(asked[1], &frame[1], &frame[2], &lba)
                                                      : PS1_MMCE_FS_RESULT_BAD_HANDLE;
    }
    if (result == PS1_MMCE_FS_RESULT_OK) {
        ps1_fs_wire_put(frame + 3, lba, 4U);
    } else {
        memset(frame, 0, sizeof(frame));
    }
    frame[0] = (uint8_t)result;
    ps1_fs_send_frame(frame, sizeof(frame));
}

/* handle, index:u16 -> result, LBA:u32, Q[10], flags (zero unless OK), count:u16 */
void __time_critical_func(ps1_fs_cmd_get_subq)(void) {
    uint8_t handle, flags = 0U;
    uint32_t index, lba = 0U;
    uint16_t count = 0U;
    if (!ps1_fs_wire_receive(&handle, 1U) || !ps1_fs_wire_receive_number(&index, 2U)) {
        return;
    }
    uint8_t frame[18] = {0};
    ps1_mmce_fs_result_t result = PS1_MMCE_FS_RESULT_INTERNAL;
    if (fs_tables_ready()) {
        result = ps1_mmce_fs_is_disc_handle(handle) ? ps1_mmce_fs_disc_subq((uint16_t)index, &lba, frame + 5, &flags, &count)
                                                    : PS1_MMCE_FS_RESULT_BAD_HANDLE;
    }
    if (result == PS1_MMCE_FS_RESULT_OK) {
        ps1_fs_wire_put(frame + 1, lba, 4U);
        frame[15] = flags;
    } else {
        memset(frame, 0, sizeof(frame));
    }
    frame[0] = (uint8_t)result;
    ps1_fs_wire_put(frame + 16, count, 2U);
    ps1_fs_send_frame(frame, sizeof(frame));
}

/* handle, LBA:u32 -> result and the 8 CdlGetlocP bytes (track, index, relative
   M S F, absolute M S F; zero unless OK), so the console receives them straight
   into the command's result. Unlike GET_SUBQ it does not need an idle session:
   the resident asks during its GetlocP answer, maybe between a staged read's
   BUSY and POLL, and the lookup touches only the table filled at mount. */
void __time_critical_func(ps1_fs_cmd_get_subq_at)(void) {
    uint8_t handle, flags;
    uint8_t q[10];
    uint16_t count;
    uint32_t lba;
    if (!ps1_fs_wire_receive(&handle, 1U) || !ps1_fs_wire_receive_number(&lba, 4U)) {
        return;
    }
    ps1_mmce_fs_result_t result = ps1_mmce_fs_is_disc_handle(handle) ? ps1_mmce_fs_disc_subq_at(lba, q, &flags, &count)
                                                                     : PS1_MMCE_FS_RESULT_BAD_HANDLE;
    uint8_t frame[9] = {(uint8_t)result};
    if (result == PS1_MMCE_FS_RESULT_OK) {
        memcpy(frame + 1, q + 1, 5U); /* track, index, relative M S F */
        memcpy(frame + 6, q + 7, 3U); /* absolute M S F */
    }
    ps1_fs_send_frame(frame, sizeof(frame));
}
