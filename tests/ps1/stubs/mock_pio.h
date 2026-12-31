#pragma once
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

typedef unsigned uint;
typedef void (*gpio_irq_callback_t)(uint, uint32_t);
typedef struct { uint32_t ints[4]; } io_bank0_irq_ctrl_hw_t;
static struct {
    uint32_t intr[4];
    io_bank0_irq_ctrl_hw_t proc0_irq_ctrl, proc1_irq_ctrl;
} mock_iobank;
#define iobank0_hw (&mock_iobank)
#define NUM_CORES 2
#define NUM_BANK0_GPIOS 30
#define IO_IRQ_BANK0 0
#define GPIO_IRQ_EDGE_RISE 8u
#define GPIO_IRQ_EDGE_FALL 4u
#define GPIO_IRQ_CALLBACK_ORDER_PRIORITY 0
#define GPIO_SLEW_RATE_SLOW 0
#define GPIO_DRIVE_STRENGTH_4MA 0
#define GPIO_SLEW_RATE_FAST 1
#define GPIO_DRIVE_STRENGTH_12MA 1
#define GPIO_OVERRIDE_NORMAL 0
#define GPIO_OVERRIDE_LOW 2
#define GPIO_OVERRIDE_HIGH 3
#define PIN_PSX_ACK 16
#define PIN_PSX_SEL 17
#define PIN_PSX_CLK 18
#define PIN_PSX_CMD 19
#define PIN_PSX_DAT 20
typedef struct {
    uint32_t irq_force, fdebug, txf[4], rxf[4];
} mock_pio_hw_t;
typedef mock_pio_hw_t *PIO;
static mock_pio_hw_t mock_pio;
#define pio0 (&mock_pio)
#define pio_pins 1
#define pio_pindirs 0
#define pio_y 2

static void (*irq_handler)(void);
static bool irq_enabled;
static uint32_t gpio_events, claimed, enabled_sms, released_sms;
static unsigned programs, next_offset;
static uint mock_pc[4], mock_y[4];
static bool (*mock_rx_fifo_empty)(void), (*mock_tx_fifo_full)(void);
static bool mock_tx_fifo_pending;
static uint32_t mock_rx_word, mock_tx_word;
static unsigned mock_rx_fifo_reads, mock_tx_fifo_writes;
static bool mock_gpio_pio[NUM_BANK0_GPIOS], mock_pio_output[NUM_BANK0_GPIOS];
static unsigned mock_gpio_oeover[NUM_BANK0_GPIOS];
static bool check_output_guards;
static unsigned get_core_num(void) { return 1; }
static void check_gpio_param(uint gpio) { assert(gpio < NUM_BANK0_GPIOS); }
static void gpio_set_dir(uint pin, bool output) { (void)pin; (void)output; }
static void gpio_disable_pulls(uint pin) { (void)pin; }
static void gpio_set_slew_rate(uint pin, int rate) { (void)pin; (void)rate; }
static void gpio_set_drive_strength(uint pin, int strength) { (void)pin; (void)strength; }
static void gpio_set_outover(uint pin, uint value) { (void)pin; (void)value; }
static void gpio_set_oeover(uint pin, uint value) { mock_gpio_oeover[pin] = value; }
static void gpio_set_irq_enabled(uint gpio, uint32_t events, bool enabled) {
    assert(gpio == PIN_PSX_SEL);
    assert(!enabled || irq_handler != NULL); /* Pico SDK invariant. */
    if (enabled) gpio_events |= events;
    else gpio_events &= ~events;
}
static void irq_set_enabled(int irq, bool enabled) {
    (void)irq;
    assert(!enabled || irq_handler != NULL);
    irq_enabled = enabled;
}
static void irq_add_shared_handler(int irq, void (*handler)(void), int priority) {
    (void)irq; (void)priority;
    assert(irq_handler == NULL);
    irq_handler = handler;
}
static void irq_remove_handler(int irq, void (*handler)(void)) {
    (void)irq;
    assert(!irq_enabled && gpio_events == 0 && irq_handler == handler);
    irq_handler = NULL;
}
static uint pio_add_program(PIO pio, const int* program) {
    (void)pio; (void)program; ++programs; return next_offset++;
}
static uint pio_claim_unused_sm(PIO pio, bool required) {
    (void)pio; (void)required;
    for (uint sm = 0; sm < 4; ++sm) {
        if (!(claimed & (1u << sm))) { claimed |= 1u << sm; return sm; }
    }
    assert(false);
    return 0;
}
static void pio_remove_program(PIO pio, const int* program, uint offset) {
    (void)pio; (void)program; (void)offset; assert(programs); --programs;
}
static void pio_sm_unclaim(PIO pio, uint sm) {
    (void)pio; assert(claimed & (1u << sm)); claimed &= ~(1u << sm);
}
static void pio_set_sm_mask_enabled(PIO pio, uint32_t mask, bool enabled) {
    (void)pio;
    if (enabled) enabled_sms |= mask;
    else enabled_sms &= ~mask;
}
static void pio_restart_sm_mask(PIO pio, uint32_t mask) { (void)pio; (void)mask; }
static uint pio_encode_jmp(uint offset) { return 0x100u | offset; }
static uint pio_encode_set(int destination, uint value) {
    return destination == pio_y ? 0x200u | value : value;
}
static uint pio_sm_get_pc(PIO pio, uint sm) { (void)pio; return mock_pc[sm]; }
static void pio_sm_exec(PIO pio, uint sm, uint instruction) {
    (void)pio;
    if (instruction == 0) released_sms |= 1u << sm;
    if (instruction & 0x200u) mock_y[sm] = instruction & 31u;
}
static void pio_sm_clear_fifos(PIO pio, uint sm) { (void)pio; (void)sm; }
static void pio_sm_drain_tx_fifo(PIO pio, uint sm) { (void)pio; (void)sm; }
static void pio_interrupt_clear(PIO pio, uint irq) { (void)pio; (void)irq; }
static void pio_enable_sm_mask_in_sync(PIO pio, uint32_t mask) {
    pio_set_sm_mask_enabled(pio, mask, true);
}
static bool pio_sm_is_rx_fifo_empty(PIO pio, uint sm) {
    (void)pio;
    (void)sm;
    return !mock_rx_fifo_empty || mock_rx_fifo_empty();
}
static bool pio_sm_is_tx_fifo_empty(PIO pio, uint sm) {
    (void)pio;
    (void)sm;
    return !mock_tx_fifo_pending;
}
static uint32_t pio_sm_get(PIO pio, uint sm) {
    (void)pio;
    (void)sm;
    ++mock_rx_fifo_reads;
    return mock_rx_word;
}
static void pio_sm_put_blocking(PIO pio, uint sm, uint32_t word) { (void)pio; (void)sm; (void)word; }
static bool pio_sm_is_tx_fifo_full(PIO pio, uint sm) {
    (void)pio;
    (void)sm;
    return mock_tx_fifo_full && mock_tx_fifo_full();
}
static void pio_sm_put(PIO pio, uint sm, uint32_t word) {
    (void)pio;
    (void)sm;
    mock_tx_word = word;
    ++mock_tx_fifo_writes;
}
static uint32_t save_and_disable_interrupts(void) { return 0; }
static void restore_interrupts(uint32_t status) { (void)status; }

static const int cmd_reader_program, dat_writer_program, ack_generator_program;
static void controller_program_init(PIO pio, uint sm, uint offset) { (void)pio; (void)sm; (void)offset; }
static void ack_generator_program_init(PIO pio, uint sm, uint offset) { (void)pio; (void)sm; (void)offset; }

/* Read bursts */
#define dat_writer_wrap_target 2
#define dat_writer_wrap 8
#define burst_writer_wrap_target 0
#define burst_writer_wrap 2
#define burst_slow_wrap_target 0
#define burst_slow_wrap 2
static const int burst_writer_program, burst_slow_program;
static uint mock_wrap_target[4], mock_wrap[4];
static uint pio_get_dreq(PIO pio, uint sm, bool tx) { (void)pio; return sm + (tx ? 0u : 4u); }
static void pio_sm_set_wrap(PIO pio, uint sm, uint target, uint wrap) {
    (void)pio; mock_wrap_target[sm] = target; mock_wrap[sm] = wrap;
}
static void pio_sm_set_enabled(PIO pio, uint sm, bool enabled) { pio_set_sm_mask_enabled(pio, 1u << sm, enabled); }

#define PIO_FDEBUG_TXSTALL_LSB 24
#define PADS_BANK0_GPIO0_SCHMITT_BITS 2u
static struct { uint32_t io[NUM_BANK0_GPIOS]; } mock_pads;
#define padsbank0_hw (&mock_pads)
static void hw_set_bits(uint32_t *at, uint32_t bits) { *at |= bits; }
static void hw_clear_bits(uint32_t *at, uint32_t bits) { *at &= ~bits; }
static unsigned mock_shifted_out, mock_reader_restarts;
static uint pio_encode_out(int destination, uint bits) { (void)destination; (void)bits; ++mock_shifted_out; return 0x400u; }
static void pio_sm_restart(PIO pio, uint sm) { (void)pio; (void)sm; ++mock_reader_restarts; }
static void busy_wait_at_least_cycles(uint32_t cycles) { (void)cycles; }
static bool (*mock_gpio_get)(void);
static uint32_t (*mock_time)(void);
static bool gpio_get(uint pin) { assert(pin == PIN_PSX_CLK); return !mock_gpio_get || mock_gpio_get(); }
static uint32_t time_us_32(void) { return mock_time ? mock_time() : 0; }
