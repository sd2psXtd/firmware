/* Both production backends share one mock PIO/IRQ registry. Rename only their
   private locals to let the two C implementations coexist in this fixture. */
#include <stdio.h>
#include "pico.h"

#define pio_t ps1_pio_t
#define cmd_reader ps1_cmd_reader
#define dat_writer ps1_dat_writer
#define callbacks ps1_callbacks
#include "ps1/card_emu/ps1_card_backend_pio.c"
#undef callbacks
#undef dat_writer
#undef cmd_reader
#undef pio_t
#undef log

#define pio_t ps2_pio_t
#define cmd_reader ps2_cmd_reader
#define dat_writer ps2_dat_writer
#define callbacks ps2_callbacks
#define cmd_reader_program_init ps2_cmd_reader_program_init
#define dat_writer_program_init ps2_dat_writer_program_init
#include "ps2/card_emu/ps2_card_backend_pio.c"
#undef dat_writer_program_init
#undef cmd_reader_program_init
#undef callbacks
#undef dat_writer
#undef cmd_reader
#undef pio_t
#undef log

volatile bool ps1_card_active, ps2_card_active;
volatile int ps1_mc_reset, ps2_mc_exit_request;
atomic_bool ps1_mc_exit_request;
volatile bool mmceman_tx_queued, mmceman_timeout_detected;
volatile uint8_t mmceman_tx_byte;
void (*mmceman_callback)(void);
static int mode = MODE_PS1;
int settings_get_mode(bool temporary) { (void)temporary; return mode; }
bool settings_get_mca_enabled(void) { return false; }
void sleep_ms(uint32_t ms) { (void)ms; }
void ps2_mc_cmd_0x11(void) { assert(false); }

static void check_released(void) {
    assert(!irq_handler && !irq_enabled && !gpio_events);
    assert(!claimed && !programs && !enabled_sms);
}

static bool request_exit(void) {
    ps2_mc_exit_request = 1;
    return true;
}

static bool simulate_deselect(void) {
    pio_card_deselected(PIN_PSX_SEL, GPIO_IRQ_EDGE_RISE);
    return false;
}

static bool rx_ready(void) { return false; }
static void mmceman_test_callback(void) { assert(false); }

static void check_ps2_selection(void) {
    const ps2_memory_card_backend_t *backend = &ps2_card_backend_pio_console;
    backend->signalTransactionReady();
    mock_rx_word = 0x81000000;
    mock_rx_fifo_empty = rx_ready;
    uint8_t cmd = 0;
    assert(backend->receiveFirst(&cmd) == PS2_RECEIVE_OK);
    assert(cmd == 0x81 && ps2_card_active);

    mock_rx_fifo_empty = request_exit;
    assert(backend->receive(&cmd) == PS2_RECEIVE_EXIT && cmd == 0x81);
    ps2_mc_exit_request = 0;

    unsigned reads = mock_rx_fifo_reads;
    mock_rx_fifo_empty = simulate_deselect;
    assert(backend->receive(&cmd) == PS2_RECEIVE_RESET && !ps2_card_active);
    assert(mock_rx_fifo_reads == reads);
    mock_rx_fifo_empty = NULL;

    unsigned writes = mock_tx_fifo_writes;
    backend->signalTransactionReady();
    backend->respond(0x55);
    assert(mock_tx_fifo_writes == writes + 1 && mock_tx_word == 0x55);

    mock_tx_fifo_full = request_exit;
    backend->respond(0x65);
    assert(ps2_mc_exit_request && mock_tx_fifo_writes == writes + 1);
    ps2_mc_exit_request = 0;

    mock_tx_fifo_full = simulate_deselect;
    backend->respond(0x75);
    assert(backend->transactionAborted() && mock_tx_fifo_writes == writes + 1);
    mock_tx_fifo_full = NULL;

    mmceman_tx_queued = true;
    mmceman_tx_byte = 0x85;
    simulate_deselect();
    assert(!mmceman_tx_queued && mock_tx_fifo_writes == writes + 2 && mock_tx_word == 0x85);

    mmceman_callback = mmceman_test_callback;
    mmceman_tx_queued = true;
    mmceman_tx_byte = 0x95;
    mock_tx_fifo_pending = true;
    simulate_deselect();
    assert(mmceman_timeout_detected && !mmceman_tx_queued && mmceman_tx_byte == 0);
    assert(mock_tx_fifo_writes == writes + 2);
    mock_tx_fifo_pending = false;
    mmceman_timeout_detected = false;
    mmceman_callback = NULL;
}

int main(void) {
    for (unsigned cycle = 0; cycle < 3; ++cycle) {
        mode = MODE_PS1;
        ps1_card_backend_pio.init();
        ps1_card_backend_pio.reset();
        ps1_card_backend_pio.startup();
        assert(claimed == 15 && programs == 4 && irq_enabled);
        assert(gpio_events == (GPIO_IRQ_EDGE_RISE | GPIO_IRQ_EDGE_FALL));

        mode = MODE_PS2;
        ps1_card_backend_pio.shutdown();
        ps1_card_backend_pio.deinit();
        check_released();

        check_output_guards = true;
        ps2_card_backend_pio_console.init();
        assert(mock_pio_output[PIN_PSX_ACK] && mock_pio_output[PIN_PSX_DAT]);
        assert(mock_gpio_oeover[PIN_PSX_ACK] == GPIO_OVERRIDE_LOW);
        assert(mock_gpio_oeover[PIN_PSX_DAT] == GPIO_OVERRIDE_LOW);
        check_output_guards = false;
        ps2_card_backend_pio_console.reset();
        ps2_card_backend_pio_console.startup();
        assert(claimed == 3 && programs == 2 && irq_enabled);
        assert(gpio_events == GPIO_IRQ_EDGE_RISE);
        check_ps2_selection();

        mode = MODE_PS1;
        ps2_card_backend_pio_console.shutdown();
        ps2_card_backend_pio_console.deinit();
        check_released();
    }
    puts("PS1/PS2 PIO resource and IRQ handoff tests passed");
    return 0;
}
