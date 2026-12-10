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
#include "ps2/card_emu/ps2_card_backend_pio.c"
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

        ps2_card_backend_pio_console.init();
        ps2_card_backend_pio_console.reset();
        ps2_card_backend_pio_console.startup();
        assert(claimed == 3 && programs == 2 && irq_enabled);
        assert(gpio_events == GPIO_IRQ_EDGE_RISE);

        mode = MODE_PS1;
        ps2_card_backend_pio_console.shutdown();
        ps2_card_backend_pio_console.deinit();
        check_released();
    }
    puts("PS1/PS2 PIO resource and IRQ handoff tests passed");
    return 0;
}
