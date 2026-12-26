#include "pico/time.h"
#include "settings.h"
#include "ps1_card_backend_pio.h"
#include "ps1_mc_spi.pio.h"

#include "hardware/dma.h"
#include "hardware/pio.h"
#include "hardware/gpio.h"
#include "hardware/irq.h"
#include "hardware/sync.h"
#include "hardware/structs/iobank0.h"
#include "hardware/structs/padsbank0.h"
#include "pico/multicore.h"


#include <assert.h>

#include "debug.h"

#if LOG_LEVEL_PS1_PIO_BACKEND == 0
    #define log(x...)
#else
    #define log(level, fmt, x...) LOG_PRINT(LOG_LEVEL_PS1_PIO_BACKEND, level, fmt, ##x)
#endif

static void ps1_pio_set_irq_callback(gpio_irq_callback_t callback);

static void ps1_pio_reset(void);
static void ps1_pio_init(void);
static void ps1_pio_deinit(void);
static uint8_t ps1_pio_receive_cntrl(uint8_t *cmd);
static uint8_t ps1_pio_receive_mc(uint8_t *cmd);
static uint8_t ps1_pio_receive_first(uint8_t *cmd);
static void ps1_pio_respond(uint8_t ch);
static void ps1_pio_mmce_fast_ack(void);
static bool ps1_pio_burst_arm(const void *data, uint32_t length, uint8_t clock);
static bool ps1_pio_burst_wait(void);
static void ps1_pio_finish(void);
static void ps1_pio_irq_shutdown(void);
static void ps1_pio_memory_card_startup(void);

static bool ps1_pio_idle(void) {
    return settings_get_mode(true) == MODE_PS1 &&
        !settings_get_mca_enabled();
}

ps1_memory_card_backend_t ps1_card_backend_pio = {
    .idle = ps1_pio_idle,
    .switch_delay = sleep_ms,
    .init = ps1_pio_init,
    .deinit = ps1_pio_deinit,
    .reset = ps1_pio_reset,
    .startup = ps1_pio_memory_card_startup,
    .shutdown = ps1_pio_irq_shutdown,

    .recv_cntrl = ps1_pio_receive_cntrl,
    .recv_mc = ps1_pio_receive_mc,
    .receive_first = ps1_pio_receive_first,
    .respond = ps1_pio_respond,
    .finish = ps1_pio_finish,
    .mmce_fast_ack = ps1_pio_mmce_fast_ack,
    .burst_arm = ps1_pio_burst_arm,
    .burst_wait = ps1_pio_burst_wait,
};



typedef struct {
    uint32_t offset;
    uint32_t sm;
} pio_t;

static pio_t cmd_reader, dat_writer, cntrl_reader, ack_generator;

/* Bursts: dat_writer runs burst_writer, fed by one DMA channel. A second one
   drains cmd_reader; its count is the number of bytes the console clocked.
   burst_clock != 0 is for a slow SCK (PS1_BURST_*): its pad then has no
   hysteresis, so cmd_reader may count edges twice. The writer itself, which is
   blind for a while after each edge, tells the end instead. */
static uint32_t burst_offset, burst_slow_offset;
static uint8_t burst_clock;
static int burst_tx_dma = -1, burst_rx_dma = -1;
static uint32_t burst_discard;
static volatile bool burst_active;

/* Back to the stock writer with DAT released. dat_writer must be stopped. */
static void __time_critical_func(burst_restore)(void) {
    pio_sm_exec(pio0, dat_writer.sm, pio_encode_set(pio_pindirs, 0));
    pio_sm_exec(pio0, dat_writer.sm, pio_encode_set(pio_pins, 0));
    hw_set_bits(&padsbank0_hw->io[PIN_PSX_CLK], PADS_BANK0_GPIO0_SCHMITT_BITS);
    pio_sm_set_wrap(pio0, dat_writer.sm, dat_writer.offset + dat_writer_wrap_target, dat_writer.offset + dat_writer_wrap);
    burst_active = false;
}

static void __time_critical_func(burst_abort)(void) {
    if (burst_active) {
        dma_channel_abort((uint)burst_tx_dma);
        dma_channel_abort((uint)burst_rx_dma);
        burst_restore();
    }
}

static void __time_critical_func(ps1_pio_reset)(void) {
    pio_set_sm_mask_enabled(pio0, (1 << cmd_reader.sm) | (1 << dat_writer.sm) | (1 << cntrl_reader.sm) | (1 << ack_generator.sm), false);
    burst_abort();
    pio_restart_sm_mask(pio0, (1 << cmd_reader.sm) | (1 << dat_writer.sm) | (1 << cntrl_reader.sm) | (1 << ack_generator.sm));

    pio_sm_exec(pio0, cmd_reader.sm, pio_encode_jmp(cmd_reader.offset));
    pio_sm_exec(pio0, dat_writer.sm, pio_encode_jmp(dat_writer.offset));
    pio_sm_exec(pio0, cntrl_reader.sm, pio_encode_jmp(cntrl_reader.offset));
    pio_sm_exec(pio0, ack_generator.sm,pio_encode_set(pio_pindirs, 0));
    pio_sm_exec(pio0, ack_generator.sm, pio_encode_jmp(ack_generator.offset));
    /* stock ACK delay for every selection (MMCE fast ACK lasts one selection) */
    pio_sm_exec(pio0, ack_generator.sm, pio_encode_set(pio_y, PS1_ACK_DELAY_STOCK));

    pio_sm_clear_fifos(pio0, cmd_reader.sm);
    pio_sm_clear_fifos(pio0, cntrl_reader.sm);
    pio_sm_drain_tx_fifo(pio0, dat_writer.sm);
    pio_interrupt_clear(pio0, 4);

    pio_enable_sm_mask_in_sync(pio0, (1 << cmd_reader.sm) | (1 << dat_writer.sm) | (1 << cntrl_reader.sm) | (1 << ack_generator.sm));

    ps1_mc_reset = 1;
}

static void __time_critical_func(ps1_pio_init)(void) {
    /* Set all pins as floating inputs */
    gpio_set_dir(PIN_PSX_ACK, 0);
    gpio_set_dir(PIN_PSX_SEL, 0);
    gpio_set_dir(PIN_PSX_CLK, 0);
    gpio_set_dir(PIN_PSX_CMD, 0);
    gpio_set_dir(PIN_PSX_DAT, 0);
    gpio_disable_pulls(PIN_PSX_ACK);
    gpio_disable_pulls(PIN_PSX_SEL);
    gpio_disable_pulls(PIN_PSX_CLK);
    gpio_disable_pulls(PIN_PSX_CMD);
    gpio_disable_pulls(PIN_PSX_DAT);

    cmd_reader.offset = pio_add_program(pio0, &cmd_reader_program);
    cmd_reader.sm = pio_claim_unused_sm(pio0, true);
    log(LOG_TRACE, "cmd_reader offset %d, sm %d\n", cmd_reader.offset, cmd_reader.sm);

    dat_writer.offset = pio_add_program(pio0, &dat_writer_program);
    dat_writer.sm = pio_claim_unused_sm(pio0, true);
    log(LOG_TRACE, "dat_writer offset %d, sm %d\n", dat_writer.offset, dat_writer.sm);

    cntrl_reader.offset = pio_add_program(pio0, &cmd_reader_program);
    cntrl_reader.sm = pio_claim_unused_sm(pio0, true);
    log(LOG_TRACE, "cntrl_reader offset %d, sm %d\n", cntrl_reader.offset, cntrl_reader.sm);

    ack_generator.offset = pio_add_program(pio0, &ack_generator_program);
    ack_generator.sm = pio_claim_unused_sm(pio0, true);
    log(LOG_TRACE, "ack_generator offset %d, sm %d\n", ack_generator.offset, ack_generator.sm);

    burst_offset = pio_add_program(pio0, &burst_writer_program);
    burst_slow_offset = pio_add_program(pio0, &burst_slow_program);
    burst_tx_dma = dma_claim_unused_channel(true);
    burst_rx_dma = dma_claim_unused_channel(true);
    burst_active = false;

    cmd_reader_program_init(pio0, cmd_reader.sm, cmd_reader.offset);
    dat_writer_program_init(pio0, dat_writer.sm, dat_writer.offset);
    controller_program_init(pio0, cntrl_reader.sm, cntrl_reader.offset);
    ack_generator_program_init(pio0, ack_generator.sm, ack_generator.offset);
}



static void ps1_pio_deinit(void) {
        // Stop the machines before their programs/resources are released.
    const uint32_t sm_mask =
        (1u << cmd_reader.sm) | (1u << dat_writer.sm) | (1u << cntrl_reader.sm) | (1u << ack_generator.sm);

    pio_set_sm_mask_enabled(pio0, sm_mask, false);

    burst_abort();
    dma_channel_unclaim((uint)burst_tx_dma);
    dma_channel_unclaim((uint)burst_rx_dma);
    burst_tx_dma = burst_rx_dma = -1;

    pio_remove_program(pio0, &burst_writer_program, burst_offset);
    pio_remove_program(pio0, &burst_slow_program, burst_slow_offset);
    pio_remove_program(pio0, &cmd_reader_program, cmd_reader.offset);
    pio_remove_program(pio0, &cmd_reader_program, cntrl_reader.offset);
    pio_remove_program(pio0, &dat_writer_program, dat_writer.offset);
    pio_remove_program(pio0, &ack_generator_program,
        ack_generator.offset);

    pio_sm_unclaim(pio0, cmd_reader.sm);
    pio_sm_unclaim(pio0, cntrl_reader.sm);
    pio_sm_unclaim(pio0, dat_writer.sm);
    pio_sm_unclaim(pio0, ack_generator.sm);

    log(LOG_TRACE, "Unclaimed %u, %u, %u!\n", cmd_reader.sm, dat_writer.sm, cntrl_reader.sm);
}

static uint8_t __time_critical_func(ps1_pio_receive_mc)(uint8_t *cmd) {
    while (pio_sm_is_rx_fifo_empty(pio0, cmd_reader.sm) && pio_sm_is_rx_fifo_empty(pio0, cmd_reader.sm))  {
        if (atomic_load_explicit(&ps1_mc_exit_request, memory_order_relaxed))
            return PS1_RECEIVE_EXIT;
        if (ps1_mc_reset)
            return PS1_RECEIVE_RESET;
    }
    *cmd = (pio_sm_get(pio0, cmd_reader.sm) >> 24);
    return PS1_RECEIVE_OK;
}

static uint8_t __time_critical_func(ps1_pio_receive_cntrl)(uint8_t *cmd) {
    while (pio_sm_is_rx_fifo_empty(pio0, cntrl_reader.sm) && pio_sm_is_rx_fifo_empty(pio0, cntrl_reader.sm))  {
        if (atomic_load_explicit(&ps1_mc_exit_request, memory_order_relaxed))
            return PS1_RECEIVE_EXIT;
        if (ps1_mc_reset)
            return PS1_RECEIVE_RESET;
    }
    *cmd = (pio_sm_get(pio0, cntrl_reader.sm) >> 24);
    return PS1_RECEIVE_OK;
}

static uint8_t __time_critical_func(ps1_pio_receive_first)(uint8_t *cmd) {
    while (!ps1_mc_reset && !ps1_mc_reset && !ps1_mc_reset && !ps1_mc_reset && !ps1_mc_reset) {
        if (atomic_load_explicit(&ps1_mc_exit_request, memory_order_relaxed))
            return PS1_RECEIVE_EXIT;
    }
    ps1_mc_reset = 0;
    return ps1_pio_receive_mc(cmd);
}

static void ps1_pio_finish(void) {}

/* MMCE FS fast ACK (0.5 us delay) for the rest of this selection: only the
 * ACK machine's Y changes, read by its next "mov x, y". Switched only while
 * it waits for a request (not inside a pulse), otherwise the stock delay
 * stays. ps1_pio_reset (every deselect) restores PS1_ACK_DELAY_STOCK. */
static void __time_critical_func(ps1_pio_mmce_fast_ack)(void) {
    if (pio_sm_get_pc(pio0, ack_generator.sm) != ack_generator.offset + 1u)
        return;
    pio_sm_exec(pio0, ack_generator.sm, pio_encode_set(pio_y, PS1_ACK_DELAY_FAST));
}

/* Queue a response byte only while this selection lasts. A response waiting
 * for FIFO space when the console ends the selection (it may stop reading a
 * stream early) would otherwise be queued after the deselect reset: the next
 * selection on this port, typically a controller poll, would clock it out and
 * dat_writer would then hold DAT in the byte's last bit (low) for the rest of
 * that frame, so the controller's reply reads 0x00. The SEL interrupt runs on
 * this core: the check and the push are atomic with respect to it. */
static void __time_critical_func(ps1_pio_respond)(uint8_t ch) {
    while (pio_sm_is_tx_fifo_full(pio0, dat_writer.sm)) {
        if (!ps1_card_active || atomic_load_explicit(&ps1_mc_exit_request, memory_order_relaxed))
            return;
    }
    uint32_t irq = save_and_disable_interrupts();
    if (ps1_card_active && !atomic_load_explicit(&ps1_mc_exit_request, memory_order_relaxed))
        pio_sm_put(pio0, dat_writer.sm, ~ch & 0xFF);
    restore_interrupts(irq);
}


/* The console has clocked the last received byte and waits for its /ACK, so
 * dat_writer stalls on an empty FIFO and SCK is idle: writer and DMA can be
 * switched without a race. The /ACK is raised by hand once the first bytes are
 * queued; burst_writer raises none. The SEL interrupt runs on this core and is
 * held off, so a deselect either prevents the burst or finds it set up far
 * enough for ps1_pio_reset to tear it down.
 * PS1_BURST_EARLY: that many bits are moved out by hand before the first clock,
 * for the SCK pulses the card will miss: after a rest, a slow SCK needs one or
 * two of them to reach the input's threshold at all. Four zero bytes lead, so
 * the bits the console samples meanwhile are the ones it expects. */
static bool __time_critical_func(ps1_pio_burst_arm)(const void *data, uint32_t length, uint8_t clock) {
    uint32_t irq = save_and_disable_interrupts();
    if (!ps1_card_active || ps1_mc_reset || atomic_load_explicit(&ps1_mc_exit_request, memory_order_relaxed)) {
        restore_interrupts(irq);
        return false;
    }
    pio_sm_set_enabled(pio0, dat_writer.sm, false);
    burst_active = true;
    burst_clock = clock;
    pio_sm_exec(pio0, dat_writer.sm, pio_encode_set(pio_pins, 1));
    pio_sm_exec(pio0, dat_writer.sm, pio_encode_set(pio_pindirs, 1));
    if (clock & PS1_BURST_FALLING) {
        pio_sm_set_wrap(pio0, dat_writer.sm, burst_slow_offset + burst_slow_wrap_target, burst_slow_offset + burst_slow_wrap);
        pio_sm_exec(pio0, dat_writer.sm, pio_encode_jmp(burst_slow_offset));
    } else {
        pio_sm_set_wrap(pio0, dat_writer.sm, burst_offset + burst_writer_wrap_target, burst_offset + burst_writer_wrap);
        pio_sm_exec(pio0, dat_writer.sm, pio_encode_jmp(burst_offset));
    }

    if (clock) {
        hw_clear_bits(&padsbank0_hw->io[PIN_PSX_CLK], PADS_BANK0_GPIO0_SCHMITT_BITS);
        for (unsigned lead = (clock & PS1_BURST_EARLY) ? PS1_BURST_LEAD : 0U; lead != 0U; --lead)
            pio_sm_put(pio0, dat_writer.sm, 0U);
    } else {
        dma_channel_config rx = dma_channel_get_default_config((uint)burst_rx_dma);
        channel_config_set_transfer_data_size(&rx, DMA_SIZE_32);
        channel_config_set_read_increment(&rx, false);
        channel_config_set_dreq(&rx, pio_get_dreq(pio0, cmd_reader.sm, false));
        dma_channel_configure((uint)burst_rx_dma, &rx, &burst_discard, &pio0->rxf[cmd_reader.sm], length, true);
    }

    dma_channel_config tx = dma_channel_get_default_config((uint)burst_tx_dma);
    channel_config_set_transfer_data_size(&tx, DMA_SIZE_8);
    channel_config_set_dreq(&tx, pio_get_dreq(pio0, dat_writer.sm, true));
    channel_config_set_high_priority(&tx, true);
    dma_channel_configure((uint)burst_tx_dma, &tx, &pio0->txf[dat_writer.sm], data, length, true);

    pio_sm_set_enabled(pio0, dat_writer.sm, true);
    while (pio_sm_is_tx_fifo_empty(pio0, dat_writer.sm)) {}
    for (unsigned early = clock & PS1_BURST_EARLY; early != 0U; --early) {
        busy_wait_at_least_cycles(32U);   /* the writer waits for the first falling edge by then */
        pio_sm_exec(pio0, dat_writer.sm, pio_encode_out(pio_pins, 1));
    }
    pio0->irq_force = 1u << 4;
    restore_interrupts(irq);
    return true;
}

/* All bytes are in the FIFO, then the writer stalls on it empty: the last bit is
 * on the line, but not yet sampled. The console waits for the /ACK after its last
 * byte, so SCK rests. False: the selection ended. */
static bool __time_critical_func(burst_slow_end)(void) {
    const uint32_t stalled = 1U << (PIO_FDEBUG_TXSTALL_LSB + dat_writer.sm);
    bool queued = false;
    uint32_t since = time_us_32();
    while (ps1_card_active && !atomic_load_explicit(&ps1_mc_exit_request, memory_order_relaxed)) {
        if (!queued) {
            queued = !dma_channel_is_busy((uint)burst_tx_dma);
            pio0->fdebug = stalled;   /* bytes are left: an earlier stall */
            since = time_us_32();
        } else if (!(pio0->fdebug & stalled) || !gpio_get(PIN_PSX_CLK)) {
            since = time_us_32();
        } else if (time_us_32() - since >= PS1_BURST_REST_US) {
            return true;
        }
    }
    return false;
}

static bool __time_critical_func(ps1_pio_burst_wait)(void) {
    if (burst_clock) {
        if (!burst_slow_end())
            return false;
    } else {
        while (dma_channel_is_busy((uint)burst_rx_dma)) {
            if (!ps1_card_active || atomic_load_explicit(&ps1_mc_exit_request, memory_order_relaxed))
                return false;
        }
    }
    uint32_t irq = save_and_disable_interrupts();
    bool complete = burst_active;   /* false: a deselect already reset the PIO */
    if (complete) {
        pio_sm_set_enabled(pio0, dat_writer.sm, false);
        burst_restore();
        if (burst_clock) {   /* cmd_reader starts over, in step with the console again */
            pio_sm_set_enabled(pio0, cmd_reader.sm, false);
            pio_sm_restart(pio0, cmd_reader.sm);
            pio_sm_clear_fifos(pio0, cmd_reader.sm);
            pio_sm_exec(pio0, cmd_reader.sm, pio_encode_jmp(cmd_reader.offset));
            pio_sm_set_enabled(pio0, cmd_reader.sm, true);
        }
        /* Resume at "pull block": the last byte is out, the OSR is empty. */
        pio_sm_exec(pio0, dat_writer.sm, pio_encode_jmp(dat_writer.offset + dat_writer_wrap_target));
        pio_sm_set_enabled(pio0, dat_writer.sm, true);
    }
    restore_interrupts(irq);
    return complete;
}

static void ps1_pio_irq_shutdown(void) {
            // Stop the machines before their programs/resources are released.
    const uint32_t sm_mask =
        (1u << cmd_reader.sm) | (1u << dat_writer.sm) | (1u << cntrl_reader.sm) | (1u << ack_generator.sm);

    log(LOG_TRACE, "Disable IRQ\n");
    // Prevent the handler from running again on this core.
    irq_set_enabled(IO_IRQ_BANK0, false);

    log(LOG_TRACE, "IRQ disabled\n");

    // Disable both SEL events for core 1 before removing the handler.
    // The SDK also acknowledges the selected event here.
    gpio_set_irq_enabled(PIN_PSX_SEL, GPIO_IRQ_EDGE_RISE | GPIO_IRQ_EDGE_FALL, false);

    log(LOG_TRACE, "SEL edge interrupts disabled\n");
    ps1_pio_set_irq_callback(NULL);

    /* Stop after masking SEL so a final deselect IRQ cannot restart the SMs. */
    pio_set_sm_mask_enabled(pio0, sm_mask, false);
    burst_abort();
    /* Disabled state machines retain their pin directions. Release the bus
       even when a switch interrupts a byte or ACK pulse. */
    pio_sm_exec(pio0, dat_writer.sm, pio_encode_set(pio_pindirs, 0));
    pio_sm_exec(pio0, ack_generator.sm, pio_encode_set(pio_pindirs, 0));
    ps1_card_active = false;
}


static gpio_irq_callback_t callbacks[NUM_CORES];


static void __time_critical_func(card_deselected)(uint gpio, uint32_t event_mask) {
    if (gpio == PIN_PSX_SEL && (event_mask & GPIO_IRQ_EDGE_RISE)) {
        ps1_pio_reset();
        ps1_card_active = false;
    } else if (gpio == PIN_PSX_SEL && (event_mask & GPIO_IRQ_EDGE_FALL)) {
        ps1_card_active = true;
    }

}


static void __time_critical_func(RAM_gpio_acknowledge_irq)(uint gpio, uint32_t events) {
    check_gpio_param(gpio);
    iobank0_hw->intr[gpio / 8] = events << (4 * (gpio % 8));
}

static void __time_critical_func(RAM_gpio_default_irq_handler)(void) {
    uint core = get_core_num();
    gpio_irq_callback_t callback = callbacks[core];
    io_bank0_irq_ctrl_hw_t *irq_ctrl_base = core ? &iobank0_hw->proc1_irq_ctrl : &iobank0_hw->proc0_irq_ctrl;
    for (uint gpio = 0; gpio < NUM_BANK0_GPIOS; gpio+=8) {
        uint32_t events8 = irq_ctrl_base->ints[gpio >> 3u];
        // note we assume events8 is 0 for non-existent GPIO
        for(uint i=gpio;events8 && i<gpio+8;i++) {
            uint32_t events = events8 & 0xfu;
            if (events) {
                RAM_gpio_acknowledge_irq(i, events);
                if (callback) {
                    callback(i, events);
                }
            }
            events8 >>= 4;
        }
    }
}

static void ps1_pio_set_irq_callback(gpio_irq_callback_t callback) {
    uint core = get_core_num();
    if (callbacks[core]) {
        if (!callback) {
            irq_remove_handler(IO_IRQ_BANK0, RAM_gpio_default_irq_handler);
        }
        callbacks[core] = callback;
    } else if (callback) {
        callbacks[core] = callback;
        irq_add_shared_handler(IO_IRQ_BANK0, RAM_gpio_default_irq_handler, GPIO_IRQ_CALLBACK_ORDER_PRIORITY);
    }
}

static void ps1_pio_set_irq_enabled_with_callback(uint gpio, uint32_t events, bool enabled, gpio_irq_callback_t callback) {
    ps1_pio_set_irq_callback(callback);
    gpio_set_irq_enabled(gpio, events, enabled);
    if (enabled) irq_set_enabled(IO_IRQ_BANK0, true);
}


static void ps1_pio_memory_card_startup(void) {
    DPRINTF("Secondary core!\n");

    ps1_pio_set_irq_enabled_with_callback(PIN_PSX_SEL, GPIO_IRQ_EDGE_RISE, 1, card_deselected);
    ps1_pio_set_irq_enabled_with_callback(PIN_PSX_SEL, GPIO_IRQ_EDGE_FALL, 1, card_deselected);

    gpio_set_slew_rate(PIN_PSX_DAT, GPIO_SLEW_RATE_SLOW);
    gpio_set_drive_strength(PIN_PSX_DAT, GPIO_DRIVE_STRENGTH_4MA);

}
