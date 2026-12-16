#pragma once
/*
 * Byte-level model of the hardware MX4SIO mode uses, for the host protocol
 * test (test_protocol.c). One translation unit: the test includes the
 * firmware sources after this header.
 *
 * Writer: TX FIFO (8, joined), X fill and the one-byte look-ahead of
 * sdg_writer, which pulls the next byte before the host's 8th rising edge,
 * i.e. before Core 1 sees the CMD byte clocked at the same time. Reader: RX
 * FIFO (8, joined), only fed while SEL is low. DMA: paced by the FIFOs.
 * The PIO programs themselves are checked by test_select.py.
 */
#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef unsigned int uint;

#define __time_critical_func(x) x
#define tight_loop_contents()   ((void)0)
#define DPRINTF(...)            ((void)0)

/* ---------------------------------------------------------------- PIO */

typedef struct {
    volatile uint32_t shiftctrl;
} sim_sm_hw_t;

typedef struct {
    sim_sm_hw_t sm[4];
    volatile uint32_t txf[4];
    volatile uint32_t rxf[4];
} pio_hw_t;
typedef pio_hw_t *PIO;

static pio_hw_t sim_pio0_hw, sim_pio1_hw;
#define pio0 (&sim_pio0_hw)
#define pio1 (&sim_pio1_hw)
#define PIO_SM0_SHIFTCTRL_FJOIN_TX_BITS (1u << 30)

typedef struct {
    const char *name;
} pio_program_t;

enum pio_src_dest { pio_pins, pio_x, pio_y, pio_null, pio_osr, pio_isr };

#define SIM_ENC_MOV      0x10000u
#define SIM_ENC_MOV_NOT  0x20000u

static inline uint pio_encode_mov(enum pio_src_dest d, enum pio_src_dest s) {
    return SIM_ENC_MOV | (d << 4) | s;
}
static inline uint pio_encode_mov_not(enum pio_src_dest d, enum pio_src_dest s) {
    return SIM_ENC_MOV_NOT | (d << 4) | s;
}
#define SIM_FIFO_DEPTH 8u

static struct {
    uint32_t fifo[SIM_FIFO_DEPTH];
    uint n;
} sim_tx, sim_rx;

static struct {
    uint writer_sm, reader_sm;
    uint next_offset, claimed;
    uint32_t x;          /* fill */
    uint8_t look;        /* look-ahead byte, shifted out next */
    bool enabled;
} sim;

static inline void sim_fifo_push(uint32_t *f, uint *n, uint32_t v) {
    assert(*n < SIM_FIFO_DEPTH);
    f[(*n)++] = v;
}
static inline uint32_t sim_fifo_pop(uint32_t *f, uint *n) {
    assert(*n > 0);
    uint32_t v = f[0];
    memmove(f, f + 1, --(*n) * sizeof(*f));
    return v;
}

static inline uint pio_add_program(PIO pio, const pio_program_t *p) {
    (void)pio;
    (void)p;
    uint offset = sim.next_offset;
    sim.next_offset += 8;
    return offset;
}
static inline void pio_remove_program(PIO pio, const pio_program_t *p, uint offset) {
    (void)pio; (void)p; (void)offset;
}
static inline int pio_claim_unused_sm(PIO pio, bool required) {
    (void)pio;
    (void)required;
    assert(sim.claimed < 4);
    return (int)sim.claimed++;
}
static inline void pio_sm_unclaim(PIO pio, uint sm) {
    (void)pio; (void)sm;
}

static inline void pio_sm_exec(PIO pio, uint sm, uint instr) {
    assert(pio == pio0);
    assert(sm == sim.writer_sm);
    switch (instr) {
        case SIM_ENC_MOV | (pio_x << 4) | pio_null: sim.x = 0; break;
        case SIM_ENC_MOV_NOT | (pio_x << 4) | pio_null: sim.x = ~0u; break;
        case SIM_ENC_MOV_NOT | (pio_osr << 4) | pio_null: sim.look = 0xFF; break;
        case SIM_ENC_MOV_NOT | (pio_pins << 4) | pio_null: break;
        default: assert(!"unexpected writer instruction");
    }
}

static inline bool pio_sm_is_tx_fifo_empty(PIO pio, uint sm) {
    (void)pio;
    assert(sm == sim.writer_sm);
    return sim_tx.n == 0;
}
static inline bool pio_sm_is_rx_fifo_empty(PIO pio, uint sm) {
    (void)pio;
    assert(sm == sim.reader_sm);
    return sim_rx.n == 0;
}
static inline uint32_t pio_sm_get(PIO pio, uint sm) {
    (void)pio;
    assert(sm == sim.reader_sm);
    return sim_fifo_pop(sim_rx.fifo, &sim_rx.n);
}
static inline void pio_sm_put(PIO pio, uint sm, uint32_t v) {
    (void)pio;
    assert(sm == sim.writer_sm);
    sim_fifo_push(sim_tx.fifo, &sim_tx.n, v);
}
static inline void pio_set_sm_mask_enabled(PIO pio, uint32_t mask, bool en) {
    (void)pio;
    if (mask & (1u << sim.writer_sm))
        sim.enabled = en;
}
static inline void pio_enable_sm_mask_in_sync(PIO pio, uint32_t mask) {
    pio_set_sm_mask_enabled(pio, mask, true);
}
static inline void pio_sm_set_consecutive_pindirs(PIO pio, uint sm, uint pin, uint n, bool out) {
    (void)pio; (void)sm; (void)pin; (void)n; (void)out;
}
static inline uint pio_get_dreq(PIO pio, uint sm, bool tx) {
    (void)pio;
    return sm * 2u + (tx ? 0u : 1u);
}

static inline void hw_xor_bits(volatile uint32_t *addr, uint32_t mask) {
    *addr ^= mask;
    if (addr == &pio0->sm[sim.writer_sm].shiftctrl && (mask & PIO_SM0_SHIFTCTRL_FJOIN_TX_BITS))
        sim_tx.n = 0; /* changing the join flushes the FIFOs */
}
/* Generated header stand-in (mx4sio_spi.pio.h) */
static const pio_program_t sdg_reader_program = {"reader"};
static const pio_program_t sdg_gate_program = {"gate"};
static const pio_program_t sdg_writer_program = {"writer"};
static inline void sdg_reader_program_init(PIO pio, uint sm, uint offset) {
    (void)pio;
    (void)offset;
    sim.reader_sm = sm;
}
static inline void sdg_gate_program_init(PIO pio, uint sm, uint offset) {
    (void)pio;
    (void)sm;
    (void)offset;
}
static inline void sdg_writer_program_init(PIO pio, uint sm, uint offset) {
    (void)pio;
    (void)offset;
    sim.writer_sm = sm;
    sim.x = ~0u;
    sim.look = 0xFF;
    sim_tx.n = sim_rx.n = 0;
}

/* ---------------------------------------------------------------- DMA */

typedef struct {
    int unused;
} dma_channel_config;
enum { DMA_SIZE_8 };

static struct {
    volatile void *write, *read;
    uint32_t count;
    bool claimed;
} sim_dma[2];

static inline int dma_claim_unused_channel(bool required) {
    (void)required;
    for (int i = 0; i < 2; ++i)
        if (!sim_dma[i].claimed) {
            sim_dma[i].claimed = true;
            return i;
        }
    assert(!"no DMA channel");
    return -1;
}
static inline void dma_channel_unclaim(uint ch) {
    sim_dma[ch].claimed = false;
}
static inline dma_channel_config dma_channel_get_default_config(uint ch) {
    (void)ch;
    return (dma_channel_config){0};
}
static inline void channel_config_set_transfer_data_size(dma_channel_config *c, int s) { (void)c; (void)s; }
static inline void channel_config_set_read_increment(dma_channel_config *c, bool b) { (void)c; (void)b; }
static inline void channel_config_set_write_increment(dma_channel_config *c, bool b) { (void)c; (void)b; }
static inline void channel_config_set_dreq(dma_channel_config *c, uint d) { (void)c; (void)d; }

static inline bool sim_dma_is_tx(uint ch) {
    const volatile uint8_t *w = (const volatile uint8_t *)sim_dma[ch].write;
    const volatile uint8_t *f = (const volatile uint8_t *)pio0->txf;
    return w >= f && w < f + sizeof(pio0->txf);
}

static inline void sim_dma_pump(void) {
    for (uint ch = 0; ch < 2; ++ch) {
        if (!sim_dma[ch].count)
            continue;
        if (sim_dma_is_tx(ch)) {
            while (sim_dma[ch].count && sim_tx.n < SIM_FIFO_DEPTH) {
                const uint8_t *src = (const uint8_t *)sim_dma[ch].read;
                sim_fifo_push(sim_tx.fifo, &sim_tx.n, (uint32_t)*src << 24);
                sim_dma[ch].read = (volatile void *)(src + 1);
                --sim_dma[ch].count;
            }
        } else {
            while (sim_dma[ch].count && sim_rx.n) {
                uint8_t *dst = (uint8_t *)sim_dma[ch].write;
                *dst = (uint8_t)sim_fifo_pop(sim_rx.fifo, &sim_rx.n);
                sim_dma[ch].write = (volatile void *)(dst + 1);
                --sim_dma[ch].count;
            }
        }
    }
}

static inline void dma_channel_configure(uint ch, const dma_channel_config *c, volatile void *write,
                                         const volatile void *read, uint32_t count, bool trigger) {
    (void)c;
    sim_dma[ch].write = write;
    sim_dma[ch].read = (volatile void *)read;
    sim_dma[ch].count = trigger ? count : 0;
}
static inline void dma_channel_set_read_addr(uint ch, const volatile void *a, bool trigger) {
    (void)trigger;
    sim_dma[ch].read = (volatile void *)a;
}
static inline void dma_channel_set_write_addr(uint ch, volatile void *a, bool trigger) {
    (void)trigger;
    sim_dma[ch].write = a;
}
static inline void dma_channel_set_trans_count(uint ch, uint32_t n, bool trigger) {
    assert(trigger);
    sim_dma[ch].count = n;
    sim_dma_pump();
}
static inline bool dma_channel_is_busy(uint ch) {
    sim_dma_pump();
    return sim_dma[ch].count != 0;
}
static inline void dma_channel_abort(uint ch) {
    sim_dma[ch].count = 0;
}

/* ------------------------------------------------------------- GPIO, time */

enum { GPIO_OVERRIDE_NORMAL, GPIO_OVERRIDE_INVERT, GPIO_OVERRIDE_LOW, GPIO_OVERRIDE_HIGH };
enum { GPIO_SLEW_RATE_FAST = 1 };
enum { GPIO_DRIVE_STRENGTH_12MA = 3 };

static uint8_t sim_dat_oeover = GPIO_OVERRIDE_LOW;
#define GPIO_OUT 1
static bool sim_ack_driven_low; /* card present */
static uint8_t sim_ack_oeover = GPIO_OVERRIDE_LOW;
static bool sim_ack_out, sim_ack_level = true;
static inline void sim_ack_update(void) {
    sim_ack_driven_low = sim_ack_oeover == GPIO_OVERRIDE_NORMAL && sim_ack_out && !sim_ack_level;
}
static inline void gpio_set_oeover(uint pin, uint v) {
    if (pin == PIN_PSX_DAT)
        sim_dat_oeover = (uint8_t)v;
    if (pin == PIN_PSX_ACK) {
        sim_ack_oeover = (uint8_t)v;
        sim_ack_update();
    }
}
static inline void gpio_set_outover(uint pin, uint v) { (void)pin; (void)v; }
static inline void gpio_init(uint pin) {
    if (pin == PIN_PSX_ACK) {
        sim_ack_out = false;
        sim_ack_level = false;
        sim_ack_update();
    }
}
static inline void gpio_put(uint pin, bool v) {
    if (pin == PIN_PSX_ACK) {
        sim_ack_level = v;
        sim_ack_update();
    }
}
static inline void gpio_set_dir(uint pin, bool out) {
    if (pin == PIN_PSX_ACK) {
        sim_ack_out = out;
        sim_ack_update();
    }
}
static inline void gpio_disable_pulls(uint pin) { (void)pin; }
static inline void gpio_set_slew_rate(uint pin, int v) { (void)pin; (void)v; }
static inline void gpio_set_drive_strength(uint pin, int v) { (void)pin; (void)v; }

static inline uint32_t save_and_disable_interrupts(void) { return 0; }
static inline void restore_interrupts(uint32_t s) { (void)s; }

static uint64_t sim_now_us;
static struct {
    volatile uint32_t timerawl;
} sim_timer;
#define timer_hw (&sim_timer)
static void sim_advance_us(uint64_t us) {
    sim_now_us += us;
    sim_timer.timerawl = (uint32_t)sim_now_us;
}

/* Core 1 runs whenever Core 0 waits on time (mx4sio_stop) */
static void sim_core1_poll(void);
static inline uint64_t time_us_64(void) {
    sim_advance_us(1);
    sim_core1_poll();
    return sim_now_us;
}

/* ------------------------------------------------------------- multicore */

static bool sim_core1_launched;
static inline void multicore_launch_core1(void (*entry)(void)) {
    (void)entry;
    sim_core1_launched = true;
}
static inline void multicore_reset_core1(void) {
    sim_core1_launched = false;
}
static inline void multicore_lockout_victim_init(void) {}

/* --------------------------------------------------------------- SD card */

#define SIM_SECTORS 8192u
static uint8_t sim_disk[SIM_SECTORS][512];
static int64_t sim_fail_read = -1, sim_fail_write = -1;
static bool sim_fail_sync;
static inline bool sd_sync_device(void) { return !sim_fail_sync; }
static unsigned sim_sd_writes;
static uint32_t sim_write_log[64];

static inline uint32_t sd_sector_count(void) { return SIM_SECTORS + 5; }
static inline bool sd_read_sector(uint32_t lba, uint8_t *dst) {
    assert(lba < SIM_SECTORS);
    if ((int64_t)lba == sim_fail_read)
        return false;
    memcpy(dst, sim_disk[lba], 512);
    return true;
}
static inline bool sd_write_sector(uint32_t lba, const uint8_t *src) {
    assert(lba < SIM_SECTORS);
    if ((int64_t)lba == sim_fail_write)
        return false;
    if (sim_sd_writes < 64)
        sim_write_log[sim_sd_writes] = lba;
    ++sim_sd_writes;
    memcpy(sim_disk[lba], src, 512);
    return true;
}
static const uint8_t sim_cid[16] = {0x03, 'S', 'D', 'S', 'C', '6', '4', 'G', 0x80,
                                    0x12, 0x34, 0x56, 0x78, 0x01, 0x6A, 0x00};
static inline bool sd_get_raw_cid(uint8_t out[16]) {
    memcpy(out, sim_cid, 16);
    return true;
}
