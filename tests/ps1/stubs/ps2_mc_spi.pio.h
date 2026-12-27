#include "mock_pio.h"

typedef int PIO;
typedef int pio_sm_config;
enum { PIO_FIFO_JOIN_RX, PIO_FIFO_JOIN_TX };

static pio_sm_config cmd_reader_program_get_default_config(uint offset) { return (int)offset; }
static pio_sm_config dat_writer_program_get_default_config(uint offset) { return (int)offset; }
static void sm_config_set_in_pins(pio_sm_config *c, uint pin) { (void)c; (void)pin; }
static void sm_config_set_out_pins(pio_sm_config *c, uint pin, uint count) { (void)c; (void)pin; (void)count; }
static void sm_config_set_set_pins(pio_sm_config *c, uint pin, uint count) { (void)c; (void)pin; (void)count; }
static void sm_config_set_in_shift(pio_sm_config *c, bool right, bool push, uint bits) {
    (void)c; (void)right; (void)push; (void)bits;
}
static void sm_config_set_out_shift(pio_sm_config *c, bool right, bool pull, uint bits) {
    (void)c; (void)right; (void)pull; (void)bits;
}
static void sm_config_set_fifo_join(pio_sm_config *c, int join) { (void)c; (void)join; }
static void pio_sm_init(PIO pio, uint sm, uint offset, const pio_sm_config *c) {
    (void)pio; (void)sm; (void)offset; (void)c;
}
static void pio_sm_set_pins_with_mask(PIO pio, uint sm, uint32_t levels, uint32_t mask) {
    (void)pio; (void)sm; (void)levels; (void)mask;
}
static void assert_pin_guarded(uint pin) {
    if (check_output_guards && mock_gpio_pio[pin] && mock_pio_output[pin])
        assert(mock_gpio_oeover[pin] == GPIO_OVERRIDE_LOW);
}
static void pio_sm_set_consecutive_pindirs(PIO pio, uint sm, uint pin, uint count, bool output) {
    (void)pio; (void)sm;
    for (uint i = pin; i < pin + count; ++i) {
        mock_pio_output[i] = output;
        assert_pin_guarded(i);
    }
}
static void pio_gpio_init(PIO pio, uint pin) {
    (void)pio;
    mock_gpio_pio[pin] = true;
    mock_gpio_oeover[pin] = GPIO_OVERRIDE_NORMAL; /* SDK clears overrides when muxing. */
    assert_pin_guarded(pin);
}

#include "ps2_mc_spi_init.h"
