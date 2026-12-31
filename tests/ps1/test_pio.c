#include <stdio.h>
#include "pico.h"
#include "ps1/card_emu/ps1_card_backend_pio.c"

volatile bool ps1_card_active;
volatile int ps1_mc_reset;
atomic_bool ps1_mc_exit_request;
int settings_get_mode(bool temporary) { (void)temporary; return MODE_PS1; }
bool settings_get_mca_enabled(void) { return false; }
void sleep_ms(uint32_t ms) { (void)ms; }

static bool request_exit_on_full_fifo(void) {
    mock_tx_fifo_full = NULL;
    ps1_mc_exit_request = 1;
    return true;
}

static void check_response_exit(void) {
    unsigned writes = mock_tx_fifo_writes;
    ps1_card_backend_pio.respond(0x55);
    assert(mock_tx_fifo_writes == writes + 1);
    mock_tx_fifo_full = request_exit_on_full_fifo;
    ps1_card_backend_pio.respond(0x55);
    assert(ps1_mc_exit_request && mock_tx_fifo_writes == writes + 1);
    ps1_card_backend_pio.respond(0x55);
    assert(mock_tx_fifo_writes == writes + 1);
    ps1_mc_exit_request = 0;
}

static void assert_stock_writer(void) {
    assert(!burst_active && !dma_busy);
    assert(mock_wrap_target[dat_writer.sm] == dat_writer.offset + dat_writer_wrap_target);
    assert(mock_wrap[dat_writer.sm] == dat_writer.offset + dat_writer_wrap);
}

/* Ends with an armed burst. */
static void check_burst(void) {
    static const uint32_t data[4];
    mock_tx_fifo_pending = true;
    mock_pio.irq_force = 0;
    ps1_mc_reset = 0;
    assert(ps1_card_backend_pio.burst_arm(data, sizeof(data), 0));
    assert(burst_active && mock_pio.irq_force == 1u << 4 && enabled_sms == claimed);
    assert(mock_dma_count[burst_tx_dma] == 16 && mock_dma_count[burst_rx_dma] == 16);
    assert(mock_wrap_target[dat_writer.sm] == burst_offset && mock_wrap[dat_writer.sm] == burst_offset + 2);
    dma_busy = 0;
    released_sms = 0;
    assert(ps1_card_backend_pio.burst_wait());
    assert(released_sms & (1u << dat_writer.sm));
    assert(enabled_sms == claimed);
    assert_stock_writer();

    /* the console deselects in the middle: DAT is released by the interrupt */
    assert(ps1_card_backend_pio.burst_arm(data, sizeof(data), 0));
    released_sms = 0;
    card_deselected(PIN_PSX_SEL, GPIO_IRQ_EDGE_RISE);
    assert(released_sms & (1u << dat_writer.sm));
    assert_stock_writer();
    assert(!ps1_card_backend_pio.burst_wait());
    /* and nothing starts after it */
    mock_pio.irq_force = 0;
    assert(!ps1_card_backend_pio.burst_arm(data, sizeof(data), 0) && !mock_pio.irq_force);
    assert_stock_writer();
    card_deselected(PIN_PSX_SEL, GPIO_IRQ_EDGE_FALL);
    ps1_mc_reset = 0;
    assert(ps1_card_backend_pio.burst_arm(data, sizeof(data), 0));
}

/* The clock modes: no hysteresis on SCK during the burst, the end told by the writer. */
static uint32_t slow_time;
static unsigned slow_step;
static bool slow_clock(void) { return slow_step > 3; }   /* SCK is low at first */
static uint32_t slow_now(void) {
    if (!(dma_busy & (1u << burst_tx_dma)) && ++slow_step > 1) mock_pio.fdebug |= 1u << (PIO_FDEBUG_TXSTALL_LSB + dat_writer.sm);
    return slow_time += 1;
}
static void check_slow_burst(uint8_t clock) {
    static const uint32_t data[4];
    unsigned early = clock & PS1_BURST_EARLY, writes = mock_tx_fifo_writes, shifted = mock_shifted_out, restarts = mock_reader_restarts;
    uint32_t offset = (clock & PS1_BURST_FALLING) ? burst_slow_offset : burst_offset, *pad = &mock_pads.io[PIN_PSX_CLK];
    mock_tx_fifo_pending = true;
    mock_pio.irq_force = 0;
    ps1_mc_reset = 0;
    mock_gpio_get = slow_clock;
    mock_time = slow_now;
    slow_time = UINT32_MAX - 5;   /* wraps meanwhile */
    slow_step = 0;
    assert(ps1_card_backend_pio.burst_arm(data, sizeof(data), clock));
    assert(burst_active && mock_pio.irq_force == 1u << 4 && enabled_sms == claimed);
    assert(!(*pad & PADS_BANK0_GPIO0_SCHMITT_BITS));
    assert(dma_busy == 1u << burst_tx_dma && mock_dma_count[burst_tx_dma] == 16);
    assert(mock_tx_fifo_writes == writes + (early ? 4 : 0) && mock_shifted_out == shifted + early);
    assert(mock_wrap_target[dat_writer.sm] == offset && mock_wrap[dat_writer.sm] == offset + 2);
    dma_busy = 0;
    assert(ps1_card_backend_pio.burst_wait() && slow_step > 5);
    assert((*pad & PADS_BANK0_GPIO0_SCHMITT_BITS) && mock_reader_restarts == restarts + 1 && enabled_sms == claimed);
    assert_stock_writer();
    /* deselected in the middle */
    assert(ps1_card_backend_pio.burst_arm(data, sizeof(data), clock));
    card_deselected(PIN_PSX_SEL, GPIO_IRQ_EDGE_RISE);
    assert(*pad & PADS_BANK0_GPIO0_SCHMITT_BITS);
    assert_stock_writer();
    assert(!ps1_card_backend_pio.burst_wait());
    card_deselected(PIN_PSX_SEL, GPIO_IRQ_EDGE_FALL);
    ps1_mc_reset = 0;
    mock_gpio_get = NULL;
    mock_time = NULL;
}

int main(void) {
    for (unsigned session = 0; session < 3; ++session) {
        ps1_card_backend_pio.init();
        assert(claimed == 15 && programs == 6);
        for (unsigned card_switch = 0; card_switch < 3; ++card_switch) {
            ps1_card_backend_pio.reset();
            ps1_card_backend_pio.startup();
            assert(irq_handler && irq_enabled);
            assert(gpio_events == (GPIO_IRQ_EDGE_RISE | GPIO_IRQ_EDGE_FALL));
            assert(enabled_sms == claimed);
            card_deselected(PIN_PSX_SEL, GPIO_IRQ_EDGE_FALL);
            assert(ps1_card_active);
            check_response_exit();
            assert(mock_y[ack_generator.sm] == PS1_ACK_DELAY_STOCK);
            mock_pc[ack_generator.sm] = ack_generator.offset + 2;
            ps1_card_backend_pio.mmce_fast_ack();
            assert(mock_y[ack_generator.sm] == PS1_ACK_DELAY_STOCK);
            mock_pc[ack_generator.sm] = ack_generator.offset + 1;
            ps1_card_backend_pio.mmce_fast_ack();
            assert(mock_y[ack_generator.sm] == PS1_ACK_DELAY_FAST);
            for (uint8_t clock = PS1_BURST_SLOW; clock < 16; ++clock)
                if (clock == PS1_BURST_SLOW || (clock & PS1_BURST_FALLING)) check_slow_burst(clock);
            check_burst();
            card_deselected(PIN_PSX_SEL, GPIO_IRQ_EDGE_RISE);
            assert_stock_writer();
            assert(!ps1_card_active && ps1_mc_reset);
            assert(mock_y[ack_generator.sm] == PS1_ACK_DELAY_STOCK);
            ps1_card_active = true;
            if (card_switch & 1) check_burst();   /* a mode switch in the middle of one */
            ps1_card_active = true;
            released_sms = 0;
            ps1_card_backend_pio.shutdown();
            assert_stock_writer();
            assert(!irq_handler && !irq_enabled && gpio_events == 0);
            assert(!enabled_sms && !ps1_card_active);
            assert(released_sms & (1u << dat_writer.sm));
            assert(released_sms & (1u << ack_generator.sm));
            assert(claimed == 15 && programs == 6);
        }
        ps1_card_backend_pio.deinit();
        assert(!claimed && !programs && !dma_claimed && !dma_busy);
    }
    puts("PS1 PIO startup, switch, IRQ teardown and resource tests passed");
    return 0;
}
