#include <assert.h>
#include <unistd.h>

#include "ps2/card_emu/ps2_memory_card.c"

static bool mx4sio_requested;
static unsigned started, received, responded, stopped, released;
static bool fs_pending;
static unsigned fs_runs, cancellations;

int ps2_magicgate;
volatile uint8_t mmceman_mcman_retry_counter;
volatile bool mmceman_timeout_detected;
void (*mmceman_callback)(void);

void multicore_lockout_victim_init(void) {}
void ps2_history_tracker_card_changed(void) {}
void generateIvSeedNonce(void) {}
int settings_get_mode(bool current) { (void)current; return MODE_PS2; }
int settings_get_usb_mode(bool current) { (void)current; return USB_MODE_UART; }
int settings_get_ps2_variant(void) { return PS2_VARIANT_RETAIL; }
bool settings_get_mca_enabled(void) { return false; }
bool settings_get_mx4sio(void) { return mx4sio_requested; }
void settings_set_mode(int mode) { (void)mode; assert(false); }

void ps2_mmceman_abort_transfer(void) { ++cancellations; }
bool ps2_mmceman_fs_idle(void) { return !fs_pending; }
void ps2_mmceman_fs_run(void) {
    assert(fs_pending && ps2_mc_exit_request);
    fs_pending = false;
    ++fs_runs;
    /* A worker waiting on the filesystem can now finish shutting down. */
    mc_exit_response = 1;
}
void ps2_mmceman_rearm_retry_counter(void) {}
bool ps2_cardman_is_accessible(void) { return true; }
ps2_cardman_state_t ps2_cardman_get_state(void) { return PS2_CM_STATE_NORMAL; }
bool ps2_cardman_is_idle(void) { return true; }
void ps2_cardman_task(void) {}
void ps2_mc_data_interface_task(void) {}
uint64_t time_us_64(void) { return 0; }
void watchdog_reboot(uint32_t pc, uint32_t sp, uint32_t delay_ms) {
    (void)pc; (void)sp; (void)delay_ms;
    assert(false);
}
void tight_loop_contents(void) { assert(false); }

#define UNEXPECTED_COMMAND(name) void name(void) { assert(false); }
UNEXPECTED_COMMAND(ps2_mc_cmd_0x11)
UNEXPECTED_COMMAND(ps2_mc_cmd_0x12)
UNEXPECTED_COMMAND(ps2_mc_cmd_setEraseAddress)
UNEXPECTED_COMMAND(ps2_mc_cmd_setWriteAddress)
UNEXPECTED_COMMAND(ps2_mc_cmd_setReadAddress)
UNEXPECTED_COMMAND(ps2_mc_cmd_getSpecs)
UNEXPECTED_COMMAND(ps2_mc_cmd_setTerminator)
UNEXPECTED_COMMAND(ps2_mc_cmd_getTerminator)
UNEXPECTED_COMMAND(ps2_mc_cmd_writeData)
UNEXPECTED_COMMAND(ps2_mc_cmd_readData)
UNEXPECTED_COMMAND(ps2_mc_cmd_commitData)
UNEXPECTED_COMMAND(ps2_mc_cmd_erase)
UNEXPECTED_COMMAND(ps2_mc_cmd_0xBF)
UNEXPECTED_COMMAND(ps2_mc_auth_reset)
UNEXPECTED_COMMAND(ps2_mc_auth_keySelect)
UNEXPECTED_COMMAND(ps2_mc_auth)
UNEXPECTED_COMMAND(ps2_mc_sessionKeyEncr)
UNEXPECTED_COMMAND(ps2_mmceman_cmd_ping)
UNEXPECTED_COMMAND(ps2_mmceman_cmd_get_status)
UNEXPECTED_COMMAND(ps2_mmceman_cmd_get_card)
UNEXPECTED_COMMAND(ps2_mmceman_cmd_set_card)
UNEXPECTED_COMMAND(ps2_mmceman_cmd_get_channel)
UNEXPECTED_COMMAND(ps2_mmceman_cmd_set_channel)
UNEXPECTED_COMMAND(ps2_mmceman_cmd_get_gameid)
UNEXPECTED_COMMAND(ps2_mmceman_cmd_set_gameid)
UNEXPECTED_COMMAND(ps2_mmceman_cmd_unmount_bootcard)
UNEXPECTED_COMMAND(ps2_mmceman_cmd_reset)
UNEXPECTED_COMMAND(ps2_mmceman_cmd_set_card_channel)
UNEXPECTED_COMMAND(ps2_mmceman_cmd_fs_open)
UNEXPECTED_COMMAND(ps2_mmceman_cmd_fs_close)
UNEXPECTED_COMMAND(ps2_mmceman_cmd_fs_read)
UNEXPECTED_COMMAND(ps2_mmceman_cmd_fs_write)
UNEXPECTED_COMMAND(ps2_mmceman_cmd_fs_lseek)
UNEXPECTED_COMMAND(ps2_mmceman_cmd_fs_remove)
UNEXPECTED_COMMAND(ps2_mmceman_cmd_fs_mkdir)
UNEXPECTED_COMMAND(ps2_mmceman_cmd_fs_rmdir)
UNEXPECTED_COMMAND(ps2_mmceman_cmd_fs_dopen)
UNEXPECTED_COMMAND(ps2_mmceman_cmd_fs_dclose)
UNEXPECTED_COMMAND(ps2_mmceman_cmd_fs_dread)
UNEXPECTED_COMMAND(ps2_mmceman_cmd_fs_getstat)
UNEXPECTED_COMMAND(ps2_mmceman_cmd_fs_rename)
UNEXPECTED_COMMAND(ps2_mmceman_cmd_fs_lseek64)
UNEXPECTED_COMMAND(ps2_mmceman_cmd_fs_read_sector)
#undef UNEXPECTED_COMMAND

static void no_op(void) {}
static void deinit(void) { ++released; }
static void startup(void) { mc_enter_request = 0; ++started; }
static void shutdown(void) { ++stopped; }
static bool at_selection_boundary(void) { return true; }

static uint8_t receive_first(uint8_t *cmd) {
    if (++received == 1) {
        *cmd = PS2_MMCEMAN_CMD_IDENTIFIER;
        return PS2_RECEIVE_OK;
    }

    /* Core 0 requests an MX4SIO handoff with the same boot mode and USB profile. */
    mx4sio_requested = true;
    ps2_mc_exit_request = 1;
    return PS2_RECEIVE_EXIT;
}

static uint8_t receive(uint8_t *cmd) {
    (void)cmd;
    assert(received == 1);
    return PS2_RECEIVE_RESET;
}

static void respond(uint8_t byte) {
    assert(byte == 0xAA);
    ++responded;
}

ps2_memory_card_backend_t *ps2_card_backend_get(void) {
    static ps2_memory_card_backend_t backend = {
        .init = no_op,
        .deinit = deinit,
        .reset = no_op,
        .startup = startup,
        .shutdown = shutdown,
        .receiveFirst = receive_first,
        .receive = receive,
        .respond = respond,
        .transactionAborted = at_selection_boundary,
        .signalTransactionReady = no_op,
        .abort = no_op,
    };
    return &backend;
}

int main(void) {
    alarm(5); /* A worker that only pauses would wait forever for another entry. */
    mc_enter_request = 1;
    ps2_memory_card_main();
    assert(started == 1 && received == 2 && responded == 1);
    assert(stopped == 1 && released == 1 && mc_exit_response);
    assert(cancellations == 2);
    fs_pending = true; /* Last write was accepted before the worker exited. */
    ps2_memory_card_exit();
    assert(fs_runs == 1 && !fs_pending);
    assert(!memcard_running && !ps2_mc_exit_request && !mc_exit_response);

    /* The worker is blocked in fs_wait_ready until Core 0 services it. */
    memcard_running = 1;
    fs_pending = true;
    ps2_memory_card_exit();
    assert(fs_runs == 2 && !fs_pending);
    assert(!memcard_running && !ps2_mc_exit_request && !mc_exit_response);
    puts("PS2 worker survives a short MMCE request and releases the backend for MX4SIO");
    return 0;
}
