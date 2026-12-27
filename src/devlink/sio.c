#include "sio.h"
#include "bridge.h"

#include "config.h"
#include "hardware/gpio.h"
#include "hardware/pio.h"
#include "hardware/structs/iobank0.h"
#include "pico/platform.h"
#include "pico/time.h"
#include "sio.pio.h"

enum { SELECT_WAIT_US = 500, TRANSACTION_US = 25000, PROBE_LEASE_US = 25000 };
#define DL_ACK_CLKDIV 24 /* dl_ack_ps1: 0.1 us per cycle at 240 MHz */

struct machine {
    int sm;
    int offset;
    const pio_program_t *program;
};

static const PIO bus = pio0;
static struct machine cmd, dat, ack;
static uint32_t machines;
static bool ps2_bus, ps2_confirmed;
static uint32_t ps2_probe_at;
static bool armed;

static bool claim(struct machine *machine, const pio_program_t *program) {
    machine->sm = pio_claim_unused_sm(bus, false);
    machine->offset = -1;
    machine->program = program;
    if (machine->sm < 0)
        return false;
    machine->offset = pio_add_program(bus, program);
    if (machine->offset < 0) {
        pio_sm_unclaim(bus, machine->sm);
        machine->sm = -1;
        return false;
    }
    machines |= 1u << machine->sm;
    return true;
}

static void release(struct machine *machine) {
    if (machine->sm >= 0) {
        pio_remove_program(bus, machine->program, (uint)machine->offset);
        pio_sm_unclaim(bus, (uint)machine->sm);
        machine->sm = -1;
    }
}

static void float_output(uint pin) {
    gpio_set_oeover(pin, GPIO_OVERRIDE_LOW);
    gpio_init(pin);
    gpio_disable_pulls(pin);
    gpio_set_outover(pin, GPIO_OVERRIDE_NORMAL);
    gpio_set_oeover(pin, GPIO_OVERRIDE_NORMAL);
}

static void __time_critical_func(protect_ps2_outputs)(void) {
    gpio_set_oeover(PIN_PSX_ACK, GPIO_OVERRIDE_LOW);
    gpio_set_oeover(PIN_PSX_DAT, GPIO_OVERRIDE_LOW);
    gpio_set_outover(PIN_PSX_ACK, GPIO_OVERRIDE_LOW);
}

static void __time_critical_func(enable_ps2_outputs)(void) {
    gpio_set_outover(PIN_PSX_ACK, GPIO_OVERRIDE_NORMAL);
    gpio_set_oeover(PIN_PSX_DAT, GPIO_OVERRIDE_NORMAL);
    gpio_set_oeover(PIN_PSX_ACK, GPIO_OVERRIDE_NORMAL);
}

static void __time_critical_func(restart_machine)(const struct machine *machine) {
    pio_sm_clear_fifos(bus, (uint)machine->sm);
    pio_sm_exec(bus, (uint)machine->sm, pio_encode_jmp((uint)machine->offset));
}

static void __time_critical_func(reset)(void) {
    if (ps2_bus)
        protect_ps2_outputs();
    pio_set_sm_mask_enabled(bus, machines, false);
    pio_restart_sm_mask(bus, machines);
    restart_machine(&cmd);
    restart_machine(&dat);
    if (ps2_bus) {
        pio_sm_set_pins_with_mask(bus, (uint)dat.sm,
                                 (1u << PIN_PSX_ACK) | (1u << PIN_PSX_DAT),
                                 (1u << PIN_PSX_ACK) | (1u << PIN_PSX_DAT));
    } else {
        pio_sm_exec(bus, (uint)dat.sm, pio_encode_set(pio_pindirs, 0));
        pio_sm_exec(bus, (uint)ack.sm, pio_encode_set(pio_pindirs, 0));
        restart_machine(&ack);
        pio_interrupt_clear(bus, 4);
    }
    armed = false;
}

static void configure_cmd(void) {
    pio_sm_config config = dl_cmd_program_get_default_config((uint)cmd.offset);
    sm_config_set_in_pins(&config, PIN_PSX_CMD);
    sm_config_set_in_shift(&config, true, true, 8);
    sm_config_set_fifo_join(&config, PIO_FIFO_JOIN_RX);
    pio_sm_init(bus, (uint)cmd.sm, (uint)cmd.offset, &config);
}

static void configure_dat(void) {
    pio_sm_config config = ps2_bus ? dl_dat_ps2_program_get_default_config((uint)dat.offset) :
                                    dl_dat_ps1_program_get_default_config((uint)dat.offset);
    sm_config_set_out_pins(&config, PIN_PSX_DAT, 1);
    sm_config_set_set_pins(&config, ps2_bus ? PIN_PSX_ACK : PIN_PSX_DAT, 1);
    sm_config_set_out_shift(&config, true, true, 8);
    sm_config_set_fifo_join(&config, PIO_FIFO_JOIN_TX);
    pio_sm_init(bus, (uint)dat.sm, (uint)dat.offset, &config);
    if (ps2_bus) {
        /* Selecting the GPIO function clears overrides. Make the PIO
           direction safe before muxing, then restore the hardware guard. */
        pio_sm_set_consecutive_pindirs(bus, (uint)dat.sm, PIN_PSX_ACK, 1, false);
        pio_sm_set_consecutive_pindirs(bus, (uint)dat.sm, PIN_PSX_DAT, 1, false);
        pio_gpio_init(bus, PIN_PSX_ACK);
        pio_gpio_init(bus, PIN_PSX_DAT);
        protect_ps2_outputs();
        pio_sm_set_pins_with_mask(bus, (uint)dat.sm,
                                 (1u << PIN_PSX_ACK) | (1u << PIN_PSX_DAT),
                                 (1u << PIN_PSX_ACK) | (1u << PIN_PSX_DAT));
        pio_sm_set_consecutive_pindirs(bus, (uint)dat.sm, PIN_PSX_ACK, 1, true);
        pio_sm_set_consecutive_pindirs(bus, (uint)dat.sm, PIN_PSX_DAT, 1, true);
        gpio_set_slew_rate(PIN_PSX_DAT, GPIO_SLEW_RATE_FAST);
        gpio_set_drive_strength(PIN_PSX_DAT, GPIO_DRIVE_STRENGTH_12MA);
    } else {
        pio_sm_set_pins_with_mask(bus, (uint)dat.sm, 0, 1u << PIN_PSX_DAT);
        pio_sm_set_consecutive_pindirs(bus, (uint)dat.sm, PIN_PSX_DAT, 1, false);
        pio_gpio_init(bus, PIN_PSX_DAT);
        gpio_set_slew_rate(PIN_PSX_DAT, GPIO_SLEW_RATE_SLOW);
        gpio_set_drive_strength(PIN_PSX_DAT, GPIO_DRIVE_STRENGTH_4MA);
    }
}

static void configure_ack(void) {
    pio_sm_config config = dl_ack_ps1_program_get_default_config((uint)ack.offset);
    sm_config_set_set_pins(&config, PIN_PSX_ACK, 1);
    sm_config_set_clkdiv_int_frac(&config, DL_ACK_CLKDIV, 0);
    pio_sm_init(bus, (uint)ack.sm, (uint)ack.offset, &config);
    pio_sm_set_pins_with_mask(bus, (uint)ack.sm, 0, 1u << PIN_PSX_ACK);
    pio_sm_set_consecutive_pindirs(bus, (uint)ack.sm, PIN_PSX_ACK, 1, false);
    pio_gpio_init(bus, PIN_PSX_ACK);
}

bool devlink_sio_init(bool ps2) {
    ps2_bus = ps2;
    ps2_confirmed = false;
    armed = false;
    machines = 0;
    cmd.sm = dat.sm = ack.sm = -1;
    if (!claim(&cmd, &dl_cmd_program) ||
        !claim(&dat, ps2 ? &dl_dat_ps2_program : &dl_dat_ps1_program) ||
        (!ps2 && !claim(&ack, &dl_ack_ps1_program))) {
        devlink_sio_deinit();
        return false;
    }
    float_output(PIN_PSX_ACK);
    float_output(PIN_PSX_DAT);
    const uint inputs[] = {PIN_PSX_SEL, PIN_PSX_CLK, PIN_PSX_CMD};
    for (size_t i = 0; i < sizeof(inputs) / sizeof(inputs[0]); ++i) {
        gpio_init(inputs[i]);
        gpio_disable_pulls(inputs[i]);
    }
    configure_cmd();
    configure_dat();
    if (!ps2)
        configure_ack();
    reset();
    return true;
}

void devlink_sio_deinit(void) {
    gpio_set_oeover(PIN_PSX_ACK, GPIO_OVERRIDE_LOW);
    gpio_set_oeover(PIN_PSX_DAT, GPIO_OVERRIDE_LOW);
    pio_set_sm_mask_enabled(bus, machines, false);
    float_output(PIN_PSX_ACK);
    float_output(PIN_PSX_DAT);
    release(&cmd);
    release(&dat);
    release(&ack);
}

static inline bool sel_ended(void) {
    const uint32_t rising = GPIO_IRQ_EDGE_RISE << (4 * (PIN_PSX_SEL % 8));
    return (iobank0_hw->intr[PIN_PSX_SEL / 8] & rising) != 0;
}

static inline bool deselected(void) {
    return gpio_get(PIN_PSX_SEL) || sel_ended();
}

static inline bool waiting(const atomic_bool *stop, uint32_t start, uint32_t us) {
    return !atomic_load_explicit(stop, memory_order_relaxed) && time_us_32() - start < us;
}

static bool __time_critical_func(arm_if_idle)(void) {
    if (!gpio_get(PIN_PSX_SEL))
        return false;
    gpio_acknowledge_irq(PIN_PSX_SEL, GPIO_IRQ_EDGE_RISE);
    pio_enable_sm_mask_in_sync(bus, machines);
    armed = true;
    return true;
}

static bool __time_critical_func(receive)(uint8_t *byte, uint32_t start,
                                          const atomic_bool *stop) {
    while (pio_sm_is_rx_fifo_empty(bus, (uint)cmd.sm)) {
        if (deselected() || !waiting(stop, start, TRANSACTION_US))
            return false;
    }
    *byte = (uint8_t)(pio_sm_get(bus, (uint)cmd.sm) >> 24);
    return true;
}

static void __time_critical_func(send)(uint8_t byte) {
    pio_sm_put(bus, (uint)dat.sm, ps2_bus ? byte : (uint8_t)~byte);
}

/* Standard retail probe 0x81 0x11: answers FF FF 2b 55 like a card. The
   dat machine pulls ACK low when it takes a byte, which acknowledges the
   byte before it, so 0x2b is queued only after 0x11 has arrived: the SIO2
   then cannot clock byte 2 before the reply is ready. */
static bool __time_critical_func(probe)(uint32_t start, const atomic_bool *stop) {
    uint8_t command;
    enable_ps2_outputs();
    send(0xff);
    if (!receive(&command, start, stop) || command != 0x11 || deselected())
        return false;
    send(0x2b);
    send(0x55);
    return receive(&command, start, stop) && receive(&command, start, stop);
}

/* End on deselect so that the final sampled byte is retained instead of
   clearing the FIFO in an edge interrupt. A fifth full byte would not
   belong to the standard probe, and a 129th byte would not belong to DevLink. */
static bool __time_critical_func(end_of_frame)(uint32_t start, const atomic_bool *stop) {
    while (!deselected()) {
        if (!pio_sm_is_rx_fifo_empty(bus, (uint)cmd.sm) ||
            !waiting(stop, start, TRANSACTION_US))
            return false;
    }
    return pio_sm_is_rx_fifo_empty(bus, (uint)cmd.sm);
}

size_t __time_critical_func(devlink_sio_exchange)(const uint8_t *reply, size_t reply_length,
                                                 uint8_t request[DL_FRAME_MAX],
                                                 const atomic_bool *stop) {
    uint32_t start = time_us_32();
    if (ps2_confirmed && start - ps2_probe_at >= PROBE_LEASE_US)
        ps2_confirmed = false;
    while (!armed && !arm_if_idle()) {
        if (!waiting(stop, start, SELECT_WAIT_US))
            return 0;
    }
    while (gpio_get(PIN_PSX_SEL) && !sel_ended()) {
        if (!waiting(stop, start, SELECT_WAIT_US))
            return 0;
    }
    /* A short completed assertion may have started and ended before polling
       SEL; discard it along with any partial RX bytes. */
    if (sel_ended() || (reply[4] == DL_DATA && !dl_bridge_reply_current())) {
        ps2_confirmed = false;
        reset();
        (void)arm_if_idle();
        return 0;
    }

    start = time_us_32();
    bool permit = !ps2_bus || (ps2_confirmed && start - ps2_probe_at < PROBE_LEASE_US);
    ps2_confirmed = false;
    size_t complete = 0;
    if (receive(request, start, stop)) {
        if (ps2_bus && request[0] == 0x81 && !deselected()) {
            if (probe(start, stop) && end_of_frame(start, stop)) {
                ps2_probe_at = time_us_32();
                ps2_confirmed = true;
            }
        } else if (request[0] == DL_SIO_ID && permit && !deselected()) {
            if (ps2_bus)
                enable_ps2_outputs();
            /* PS2 clocks a full DL_FRAME_MAX. PS1 clocks the longer of both
               frames; the console's length is known after DL_LENGTH_KNOWN
               bytes. Each byte handed to dl_dat_ps1 ACKs the previous one,
               so stopping at `length` leaves the last byte without ACK. */
            size_t length = ps2_bus ? DL_FRAME_MAX : reply_length;
            bool known = ps2_bus;
            size_t tx = 1, rx = 1;
            while (rx < length && waiting(stop, start, TRANSACTION_US)) {
                if (!known && rx >= DL_LENGTH_KNOWN) {
                    length = dl_exchange_length(reply_length, request, rx);
                    known = true;
                }
                if (!deselected() && tx < length && (known || tx < reply_length) &&
                    !pio_sm_is_tx_fifo_full(bus, (uint)dat.sm)) {
                    send(tx < reply_length ? reply[tx] : 0);
                    ++tx;
                }
                if (!pio_sm_is_rx_fifo_empty(bus, (uint)cmd.sm)) {
                    request[rx++] = (uint8_t)(pio_sm_get(bus, (uint)cmd.sm) >> 24);
                } else if (deselected()) {
                    break;
                }
            }
            if (tx == length && rx == length && end_of_frame(start, stop))
                complete = length;
        }
    }
    reset();
    (void)arm_if_idle();
    return complete;
}
