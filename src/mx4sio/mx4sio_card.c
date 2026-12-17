/*
 * MX4SIO mode, Core 1 side: PS2 SIO2 transport and SD SPI-mode protocol.
 * Ported from FlipperMCE SDGecko Mode (src/gc/sdgecko/sdgecko_card.c); the
 * command set, read streaming and write hand-off are unchanged.
 *
 * Transport model:
 *  - sdg_reader pushes every CMD (MOSI) byte clocked while selected.
 *  - sdg_writer shifts out whatever is in its TX FIFO and 0xFF when it is
 *    empty, so idle/NCR/NAC bytes need no CPU. All response and data bytes
 *    are fed by one DMA channel.
 *  - sdg_gate drives DAT only while SEL is low, as a real card drives DO
 *    only while CS is asserted.
 *  - The three state machines share PIO0, which the memory card releases.
 *
 * Host behaviour this relies on (PS2SDK mx4sio_bd, spi_sdcard_driver.c and
 * mx4sio.c):
 *  - /ATT (SEL) is the card's CS. SIO2 controls it in hardware, and gaps
 *    can occur at byte boundaries within a command or data block. PIO
 *    qualifies clocks with SEL without a CPU interrupt or shifter reset.
 *  - Clock idles high (SPI mode 3), MSB first on the wire (the driver
 *    reverses bits for SIO2's LSB-first shifter).
 *  - R1 is polled for up to 100 bytes and the write response for 10.
 *    The 0xFE read token is also polled: 2000 bytes for registers, 100000
 *    for the first sector and 4000 for subsequent sectors.
 *  - /ACK reads low while a card is inserted: the MX4SIO adapter grounds
 *    it through its card-detect transistor (or a fixed 47 ohm). It is our
 *    presence line, like EXT on the GameCube; SIO2 sees ACK at once.
 *
 * Writes (CMD24/CMD25): mx4sio_bd sends the token, the block in two DMA
 * transfers and the CRC as two single-byte transfers, then polls the data
 * response and waits for busy to end. Unlike on the GameCube, there is time
 * for Core 1 to receive the block by DMA and queue the response itself;
 * the writer then reads busy until Core 0 has written the sector.
 */
#include "mx4sio.h"
#include <stdatomic.h>
#include "mx4sio_internal.h"

#include <string.h>

#include "hardware/dma.h"
#include "hardware/gpio.h"
#include "hardware/pio.h"
#include "hardware/sync.h"
#include "hardware/timer.h"
#include "pico/multicore.h"
#include "pico/platform.h"

#include "mx4sio_spi.pio.h"

/* The memory card mode releases PIO0; PIO1 keeps the PSRAM driver. */
#define SDG_PIO pio0

#define R1_IDLE      0x01u
#define R1_ILLEGAL   0x04u
#define R1_CRC       0x08u
#define R1_ADDRESS   0x20u
#define R1_PARAMETER 0x40u

#define DRESP_ACCEPTED 0xE5u /* data response "accepted"; bits 7..5 undefined */
#define DRESP_CRC      0xEBu
#define DRESP_WRITE    0xEDu

/* A data block spans several SIO2 transfers, so a deselect does not end it.
 * A host that abandons one is detected by time instead. */
#define SDG_WRITE_TIMEOUT_US 1000000u

static uint reader_sm, gate_sm, writer_sm;
static uint reader_offset, gate_offset, writer_offset;
static uint tx_dma, rx_dma;

/* Protocol state (Core 1 only) */
static bool idle;
static bool app_cmd;
static bool crc_enabled;
static uint8_t cmd_buf[6];
static uint8_t cmd_len;

/* Active read */
static bool reading;
static bool holding;       /* tx_dma is streaming slots[tail] */
static uint32_t read_gen;
static uint32_t read_lba;  /* next block to send */
static uint32_t read_left; /* blocks still to send */

/* Active write */
enum { WR_IDLE, WR_TOKEN, WR_DATA, WR_COMMIT };
static uint8_t wr_state;
static bool wr_multi;
static bool wr_reject;          /* CMD25: an earlier block failed, refuse the rest */
static bool wr_failed;          /* reported (and cleared) by CMD13 */
static uint32_t wr_lba;
static uint32_t wr_started;     /* timer at the start token */

/* Response buffer: R1 [+R2/R3/R7] or R1, 0xFF, token, up to 64 bytes, CRC16 */
static uint8_t resp[72];
/* A pulled R1 is still in the writer's one-byte look-ahead register.
 * Wait for a further selected byte, bounded if the host stops clocking. */
#define EXIT_DRAIN_US 20000u
static enum { EXIT_NONE, EXIT_QUEUED, EXIT_CLOCKING } exit_state;
static uint32_t exit_started;

/* -------------------------------------------------------------- transport */

static inline void __time_critical_func(writer_exec)(uint instr) {
    pio_sm_exec(SDG_PIO, writer_sm, instr);
}

static inline bool __time_critical_func(writer_fifo_empty)(void) {
    return pio_sm_is_tx_fifo_empty(SDG_PIO, writer_sm);
}

/* Empty the writer's TX FIFO without stopping it: changing the FIFO join
 * flushes the FIFOs. */
static inline void __time_critical_func(writer_clear_fifo)(void) {
    hw_xor_bits(&SDG_PIO->sm[writer_sm].shiftctrl, PIO_SM0_SHIFTCTRL_FJOIN_TX_BITS);
    hw_xor_bits(&SDG_PIO->sm[writer_sm].shiftctrl, PIO_SM0_SHIFTCTRL_FJOIN_TX_BITS);
}

static inline bool __time_critical_func(tx_busy)(void) {
    return dma_channel_is_busy(tx_dma);
}

static inline void __time_critical_func(tx_start)(const uint8_t *data, uint32_t len) {
    dma_channel_set_read_addr(tx_dma, data, false);
    dma_channel_set_trans_count(tx_dma, len, true);
}

/*
 * Discard everything queued for MISO (DMA, FIFO and the rest of the
 * look-ahead byte) and return to 0xFF fill. The writer keeps running: every
 * step is a single exec'd instruction that does not touch its program flow,
 * so byte alignment survives even if the host is clocking right now (the
 * byte in flight then turns into a mix of old bits and 1s).
 */
static void __time_critical_func(tx_flush)(void) {
    uint32_t irq = save_and_disable_interrupts();

    dma_channel_abort(tx_dma);
    writer_clear_fifo();
    writer_exec(pio_encode_mov_not(pio_x, pio_null));   /* fill 0xFF, not busy */
    writer_exec(pio_encode_mov_not(pio_osr, pio_null));  /* rest of byte: 1s */
    writer_exec(pio_encode_mov_not(pio_pins, pio_null)); /* current bit: 1 */

    restore_interrupts(irq);
    sdg_stats.flushes = sdg_stats.flushes + 1;
}

static inline bool __time_critical_func(tx_pending)(void) {
    return holding || tx_busy() || !writer_fifo_empty();
}

/* ------------------------------------------------------------------ reads */

static void __time_critical_func(read_request)(uint32_t lba, uint32_t count) {
    sdg_ring.req_lba = lba;
    sdg_ring.req_count = count;
    atomic_thread_fence(memory_order_release);
    sdg_ring.req_gen = sdg_ring.req_gen + 1;
    read_gen = sdg_ring.req_gen;
}

static void __time_critical_func(read_stop)(void) {
    if (reading || holding) {
        reading = false;
        if (holding) {
            holding = false;
            sdg_ring.tail = sdg_ring.tail + 1;
        }
        read_request(0, 0); /* invalidates all prefetched slots */
    }
}

static void __time_critical_func(read_start)(uint32_t lba, uint32_t count) {
    reading = true;
    read_lba = lba;
    read_left = count;
    read_request(lba, count);
}

static void __time_critical_func(read_service)(void) {
    if (holding) {
        if (tx_busy())
            return;
        /* Last byte is in the FIFO; the slot can be reused. */
        const sdg_slot_t *slot = &sdg_ring.slots[sdg_ring.tail % SDG_SLOT_COUNT];
        const bool error = slot->len != SDG_FRAME_SIZE;
        holding = false;
        sdg_ring.tail = sdg_ring.tail + 1;
        sdg_stats.blocks_sent = sdg_stats.blocks_sent + 1;
        ++read_lba;
        if (--read_left == 0 || error)
            reading = false;
    }

    /* Drop slots of earlier requests */
    while (sdg_ring.tail != sdg_ring.head) {
        atomic_thread_fence(memory_order_acquire);
        if (sdg_ring.slots[sdg_ring.tail % SDG_SLOT_COUNT].gen == read_gen)
            break;
        sdg_ring.tail = sdg_ring.tail + 1;
    }

    if (!reading || tx_busy() || sdg_ring.tail == sdg_ring.head)
        return;

    const sdg_slot_t *slot = &sdg_ring.slots[sdg_ring.tail % SDG_SLOT_COUNT];
    if (slot->lba != read_lba) {
        /* Cannot happen with a consistent producer; resynchronise. */
        read_start(read_lba, read_left);
        return;
    }
    holding = true;
    tx_start(slot->frame, slot->len);
}

/* ----------------------------------------------------------------- writes */

/* End busy: the fill becomes 0xFF again from the next byte on */
static inline void __time_critical_func(writer_release_busy)(void) {
    writer_exec(pio_encode_mov_not(pio_x, pio_null));
}

static void __time_critical_func(write_end)(void) {
    tx_flush();
    wr_state = WR_IDLE;
}

/* Token seen: the payload and CRC follow, in several SIO2 transfers. The
 * reader's FIFO belongs to rx_dma until all 514 bytes are in. */
static void __time_critical_func(write_data_start)(void) {
    dma_channel_set_write_addr(rx_dma, sdg_wbuf.data, false);
    dma_channel_set_trans_count(rx_dma, SDG_BLOCK_SIZE + 2u, true);
    wr_started = timer_hw->timerawl;
    wr_state = WR_DATA;
}

/*
 * Data response, then busy until the block is committed. Busy is set first:
 * a byte pulled in between reads 0x00, which the host's masked compare
 * skips, whereas a 0xFF after the response would end its busy wait.
 */
static void __time_critical_func(write_respond)(uint8_t dresp) {
    uint32_t irq = save_and_disable_interrupts();
    writer_exec(pio_encode_mov(pio_x, pio_null));
    pio_sm_put(SDG_PIO, writer_sm, (uint32_t)dresp << 24);
    restore_interrupts(irq);
}

static void __time_critical_func(write_data_service)(void) {
    if (dma_channel_is_busy(rx_dma)) {
        if (timer_hw->timerawl - wr_started < SDG_WRITE_TIMEOUT_US)
            return;
        /* The host abandoned the block */
        dma_channel_abort(rx_dma);
        sdg_stats.write_errors = sdg_stats.write_errors + 1;
        write_end();
        return;
    }

    wr_state = WR_COMMIT;

    const uint8_t *d = sdg_wbuf.data;
    if (crc_enabled &&
        sdg_crc16(d, SDG_BLOCK_SIZE) != (uint16_t)((d[SDG_BLOCK_SIZE] << 8) | d[SDG_BLOCK_SIZE + 1])) {
        sdg_stats.write_errors = sdg_stats.write_errors + 1;
        wr_failed = true;
        wr_reject = true;     /* fail the rest of a CMD25 visibly */
        write_respond(DRESP_CRC);
        return;               /* not written; wbuf stays FREE */
    }
    if (wr_lba >= sdg_card.sectors)
        wr_reject = true;     /* CMD25 ran past the end of the card */
    if (wr_reject) {
        write_respond(DRESP_WRITE);
        return;               /* reported as write error, not written */
    }

    sdg_wbuf.lba = wr_lba;
    atomic_thread_fence(memory_order_release);
    sdg_wbuf.state = SDG_WBUF_PENDING;
    write_respond(DRESP_ACCEPTED);
}

/* Busy until Core 0 has written the block, then end busy and await the next */
static void __time_critical_func(write_commit_service)(void) {
    const uint32_t state = sdg_wbuf.state;
    if (state == SDG_WBUF_PENDING)
        return;
    if (state != SDG_WBUF_FREE) {
        atomic_thread_fence(memory_order_acquire);
        if (state == SDG_WBUF_DONE_OK) {
            sdg_stats.blocks_written = sdg_stats.blocks_written + 1;
        } else {
            sdg_stats.write_errors = sdg_stats.write_errors + 1;
            wr_failed = true;
            wr_reject = true;
        }
        sdg_wbuf.state = SDG_WBUF_FREE;
    }

    writer_release_busy();
    if (!wr_multi) {
        wr_state = WR_IDLE;
        return;
    }
    ++wr_lba;
    wr_state = WR_TOKEN;
}

/* A command arrived while a write was in progress */
static void __time_critical_func(write_abort)(void) {
    if (wr_state == WR_DATA) {
        dma_channel_abort(rx_dma);
    } else if (wr_state == WR_COMMIT) {
        while (sdg_wbuf.state == SDG_WBUF_PENDING)
            tight_loop_contents();
        wr_multi = false;
        write_commit_service(); /* records the result */
    }
    write_end();
}

/* --------------------------------------------------------------- commands */

static void __time_critical_func(trace)(uint8_t cmd, uint32_t arg, uint8_t r1) {
    uint32_t head = sdg_trace.head;
    if ((uint32_t)(head - sdg_trace.tail) >= SDG_TRACE_COUNT) {
        sdg_trace.dropped = sdg_trace.dropped + 1;
        return;
    }
    sdg_trace_t *t = &sdg_trace.entries[head % SDG_TRACE_COUNT];
    t->cmd = cmd;
    t->arg = arg;
    t->r1 = r1;
    atomic_thread_fence(memory_order_release);
    sdg_trace.head = head + 1;
}

static inline uint8_t __time_critical_func(r1_base)(void) {
    return idle ? R1_IDLE : 0;
}

/* Append a data block (NAC, token, payload, CRC16) after n response bytes */
static uint32_t __time_critical_func(append_data_block)(uint32_t n, const uint8_t *data, uint32_t len) {
    resp[n++] = 0xFF; /* NAC */
    resp[n++] = SDG_TOKEN_START;
    memcpy(&resp[n], data, len);
    n += len;
    const uint16_t crc = sdg_crc16(data, len);
    resp[n++] = (uint8_t)(crc >> 8);
    resp[n++] = (uint8_t)crc;
    return n;
}

static void __time_critical_func(execute)(void) {
    const uint8_t cmd = cmd_buf[0] & 0x3Fu;
    const uint32_t arg = ((uint32_t)cmd_buf[1] << 24) | ((uint32_t)cmd_buf[2] << 16) |
                         ((uint32_t)cmd_buf[3] << 8) | cmd_buf[4];
    const bool acmd = app_cmd && cmd != 55;
    uint32_t n = 1;
    uint8_t r1;

    app_cmd = false;

    if (wr_state != WR_IDLE)
        write_abort();

    /* Any command ends a running read (CMD12 is the normal case). Only
     * flush MISO if something is actually queued; flush before releasing
     * the slot so Core 0 cannot refill it while DMA still reads it. */
    if (tx_pending())
        tx_flush();
    read_stop();

    if (crc_enabled && sdg_crc7(cmd_buf, 5) != cmd_buf[5]) {
        r1 = r1_base() | R1_CRC;
        goto respond;
    }

    if (acmd) {
        switch (cmd) {
            case 41: /* SD_SEND_OP_COND; HCS required, we are SDHC/SDXC */
                if (arg & 0x40000000u)
                    idle = false;
                r1 = r1_base();
                break;
            case 23: /* SET_WR_BLK_ERASE_COUNT: pre-erase hint, ignored */
                r1 = r1_base();
                break;
            case 13: /* SD_STATUS: R2 then a 64-byte status block */
                if (idle) {
                    r1 = R1_IDLE | R1_ILLEGAL;
                    break;
                }
                {
                    static const uint8_t status[64] = {0};
                    r1 = 0;
                    resp[0] = r1;
                    resp[1] = 0x00; /* R2 second byte */
                    n = append_data_block(2, status, sizeof(status));
                }
                trace(0x80 | cmd, arg, r1);
                tx_start(resp, n);
                return;
            default:
                r1 = r1_base() | R1_ILLEGAL;
                break;
        }
        trace(0x80 | cmd, arg, r1);
        resp[0] = r1;
        tx_start(resp, 1);
        return;
    }

    switch (cmd) {
        case 0: /* GO_IDLE_STATE */
            idle = true;
            wr_failed = false;
            crc_enabled = false;
            r1 = R1_IDLE;
            goto respond;
        case 8: /* SEND_IF_COND: R7 */
            r1 = r1_base();
            if (((arg >> 8) & 0xFu) != 0x1u) {
                r1 |= R1_PARAMETER;
                goto respond;
            }
            resp[0] = r1;
            resp[1] = 0x00;
            resp[2] = 0x00;
            resp[3] = 0x01;
            resp[4] = (uint8_t)arg;
            n = 5;
            goto respond_buf;
        case 55: /* APP_CMD */
            app_cmd = true;
            r1 = r1_base();
            goto respond;
        case 58: /* READ_OCR: R3, CCS set once ready */
            r1 = r1_base();
            resp[0] = r1;
            resp[1] = idle ? 0x00 : 0xC0;
            resp[2] = 0xFF;
            resp[3] = 0x80;
            resp[4] = 0x00;
            n = 5;
            goto respond_buf;
        case 59: /* CRC_ON_OFF */
            crc_enabled = (arg & 1u) != 0;
            r1 = r1_base();
            goto respond;
        case SDGECKO_EXIT_CMD: /* manufacturer-reserved: back to memory card mode */
            if (arg != SDGECKO_EXIT_ARG) {
                r1 = r1_base() | R1_ILLEGAL;
                goto respond;
            }
            r1 = r1_base();
            exit_started = timer_hw->timerawl;
            exit_state = EXIT_QUEUED;
            goto respond;
        default:
            break;
    }

    if (idle) {
        r1 = R1_IDLE | R1_ILLEGAL;
        goto respond;
    }

    switch (cmd) {
        case 9: /* SEND_CSD */
            r1 = 0;
            resp[0] = r1;
            n = append_data_block(1, sdg_card.csd, 16);
            goto respond_buf;
        case 10: /* SEND_CID */
            r1 = 0;
            resp[0] = r1;
            n = append_data_block(1, sdg_card.cid, 16);
            goto respond_buf;
        case 12: /* STOP_TRANSMISSION: stuff byte (look-ahead fill), R1 */
            r1 = 0;
            goto respond;
        case 13: /* SEND_STATUS: R2, "error" after a failed write */
            r1 = 0;
            resp[0] = r1;
            resp[1] = wr_failed ? 0x04 : 0x00;
            wr_failed = false;
            n = 2;
            goto respond_buf;
        case 16: /* SET_BLOCKLEN */
            r1 = arg == SDG_BLOCK_SIZE ? 0 : R1_PARAMETER;
            goto respond;
        case 17: /* READ_SINGLE_BLOCK */
        case 18: /* READ_MULTIPLE_BLOCK */
            if (arg >= sdg_card.sectors) {
                r1 = R1_ADDRESS;
                goto respond;
            }
            r1 = 0;
            read_start(arg, cmd == 17 ? 1u : sdg_card.sectors - arg);
            goto respond;
        case 24: /* WRITE_BLOCK */
        case 25: /* WRITE_MULTIPLE_BLOCK */
            if (arg >= sdg_card.sectors) {
                r1 = R1_ADDRESS;
                goto respond;
            }
            /* A failure can arrive after the host accepted the final
             * token. Refuse further writes until status is read or reset. */
            if (wr_failed) {
                r1 = R1_ILLEGAL;
                goto respond;
            }
            wr_lba = arg;
            wr_multi = cmd == 25;
            wr_reject = false;
            wr_state = WR_TOKEN;
            r1 = 0;
            goto respond;
        default:
            r1 = R1_ILLEGAL;
            goto respond;
    }

respond:
    resp[0] = r1;
    n = 1;
respond_buf:
    trace(cmd, arg, r1);
    tx_start(resp, n);
}

static inline void __time_critical_func(rx_byte)(uint8_t b) {
    if (wr_state == WR_TOKEN && cmd_len == 0) {
        if (b == (wr_multi ? SDG_TOKEN_MULTI : SDG_TOKEN_START)) {
            write_data_start();
            return;
        }
        if (wr_multi && b == SDG_TOKEN_STOP) {
            write_end(); /* every block is already on the card */
            return;
        }
    }
    if (cmd_len == 0) {
        if ((b & 0xC0u) != 0x40u)
            return; /* 0xFF filler or data echo */
        cmd_buf[0] = b;
        cmd_len = 1;
        return;
    }
    cmd_buf[cmd_len++] = b;
    if (cmd_len == sizeof(cmd_buf)) {
        cmd_len = 0;
        execute();
    }
}

/* One iteration of the Core 1 loop: MOSI bytes first, then streaming */
static inline void __time_critical_func(core1_step)(void) {
    if (exit_state != EXIT_NONE) {
        bool received = !pio_sm_is_rx_fifo_empty(SDG_PIO, reader_sm);
        if (received)
            (void)pio_sm_get(SDG_PIO, reader_sm);
        if ((exit_state == EXIT_CLOCKING && received) ||
            timer_hw->timerawl - exit_started >= EXIT_DRAIN_US) {
            sdg_exit_request = true;
        } else if (!tx_pending() && !received) {
            exit_state = EXIT_CLOCKING;
        }
        return;
    }
    if (wr_state == WR_DATA) {
        write_data_service(); /* the RX FIFO belongs to rx_dma meanwhile */
        return;
    }
    if (!pio_sm_is_rx_fifo_empty(SDG_PIO, reader_sm)) {
        rx_byte((uint8_t)pio_sm_get(SDG_PIO, reader_sm));
        return;
    }
    if (wr_state == WR_COMMIT)
        write_commit_service();
    read_service();
}

/* ------------------------------------------------------------------- init */

/* ACK released: the console's pull-up reads high, i.e. no card */
void mx4sio_report_removed(void) {
    gpio_set_oeover(PIN_PSX_ACK, GPIO_OVERRIDE_LOW);
    gpio_set_outover(PIN_PSX_ACK, GPIO_OVERRIDE_NORMAL);
}

/* ACK driven low, as the adapter's card-detect transistor does */
static void report_present(void) {
    gpio_init(PIN_PSX_ACK);
    gpio_disable_pulls(PIN_PSX_ACK);
    gpio_put(PIN_PSX_ACK, 0);
    gpio_set_dir(PIN_PSX_ACK, GPIO_OUT);
    gpio_set_oeover(PIN_PSX_ACK, GPIO_OVERRIDE_NORMAL);
}

static void init_hw(void) {
    /* The memory card may have left output overrides installed: keep DAT
     * released until sdg_gate owns its direction. */
    gpio_set_oeover(PIN_PSX_DAT, GPIO_OVERRIDE_LOW);
    gpio_init(PIN_PSX_SEL);
    gpio_init(PIN_PSX_CLK);
    gpio_init(PIN_PSX_CMD);
    gpio_set_outover(PIN_PSX_DAT, GPIO_OVERRIDE_NORMAL);
    gpio_disable_pulls(PIN_PSX_SEL);
    gpio_disable_pulls(PIN_PSX_CLK);
    gpio_disable_pulls(PIN_PSX_CMD);
    gpio_disable_pulls(PIN_PSX_DAT);

    /* Card presence (ACK): asserted once we are ready */
    mx4sio_report_removed();

    reader_offset = (uint)pio_add_program(SDG_PIO, &sdg_reader_program);
    reader_sm = (uint)pio_claim_unused_sm(SDG_PIO, true);
    gate_offset = (uint)pio_add_program(SDG_PIO, &sdg_gate_program);
    gate_sm = (uint)pio_claim_unused_sm(SDG_PIO, true);
    writer_offset = (uint)pio_add_program(SDG_PIO, &sdg_writer_program);
    writer_sm = (uint)pio_claim_unused_sm(SDG_PIO, true);

    sdg_reader_program_init(SDG_PIO, reader_sm, reader_offset);
    sdg_gate_program_init(SDG_PIO, gate_sm, gate_offset);
    sdg_writer_program_init(SDG_PIO, writer_sm, writer_offset);

    gpio_set_slew_rate(PIN_PSX_DAT, GPIO_SLEW_RATE_FAST);
    gpio_set_drive_strength(PIN_PSX_DAT, GPIO_DRIVE_STRENGTH_12MA);

    tx_dma = (uint)dma_claim_unused_channel(true);
    dma_channel_config c = dma_channel_get_default_config(tx_dma);
    channel_config_set_transfer_data_size(&c, DMA_SIZE_8);
    channel_config_set_read_increment(&c, true);
    channel_config_set_write_increment(&c, false);
    channel_config_set_dreq(&c, pio_get_dreq(SDG_PIO, writer_sm, true));
    /* Byte lane 3 = bits 31..24, the first bits shifted out */
    dma_channel_configure(tx_dma, &c, ((uint8_t *)&SDG_PIO->txf[writer_sm]) + 3,
                          NULL, 0, false);

    /* Write payloads: reader RX FIFO, byte lane 0 holds the byte */
    rx_dma = (uint)dma_claim_unused_channel(true);
    c = dma_channel_get_default_config(rx_dma);
    channel_config_set_transfer_data_size(&c, DMA_SIZE_8);
    channel_config_set_read_increment(&c, false);
    channel_config_set_write_increment(&c, true);
    channel_config_set_dreq(&c, pio_get_dreq(SDG_PIO, reader_sm, false));
    dma_channel_configure(rx_dma, &c, NULL, (const uint8_t *)&SDG_PIO->rxf[reader_sm],
                          0, false);

    gpio_set_oeover(PIN_PSX_DAT, GPIO_OVERRIDE_NORMAL);
    pio_enable_sm_mask_in_sync(SDG_PIO, (1u << reader_sm) | (1u << gate_sm) |
                                       (1u << writer_sm));
}

static void core1_init(void) {
    exit_state = EXIT_NONE;
    idle = true;
    app_cmd = false;
    crc_enabled = false;
    cmd_len = 0;
    reading = holding = false;
    read_gen = 0;
    wr_state = WR_IDLE;
    wr_multi = wr_reject = wr_failed = false;

    init_hw();
    report_present();
}

/* Stop at a block boundary: no data block being received, and a received
 * one is on the SD card (Core 0 keeps committing while it waits). */
static inline bool __time_critical_func(core1_can_stop)(void) {
    return wr_state == WR_IDLE || wr_state == WR_TOKEN ||
           (wr_state == WR_COMMIT && sdg_wbuf.state != SDG_WBUF_PENDING);
}

static void sm_stop_all(void) {
    pio_set_sm_mask_enabled(SDG_PIO, (1u << reader_sm) | (1u << gate_sm) |
                                     (1u << writer_sm), false);
    pio_sm_set_consecutive_pindirs(SDG_PIO, writer_sm, PIN_PSX_DAT, 1, false);
    gpio_set_oeover(PIN_PSX_DAT, GPIO_OVERRIDE_LOW);
}

/* Report the card as removed and stop the transport before parking. */
static void core1_shutdown(void) {
    mx4sio_report_removed();

    dma_channel_abort(tx_dma);
    dma_channel_abort(rx_dma);
    sm_stop_all();

    atomic_thread_fence(memory_order_release);
    sdg_core1_stopped = true;
}

void __time_critical_func(mx4sio_core1_main)(void) {
    multicore_lockout_victim_init();
    core1_init();
    while (!(sdg_core1_stop && core1_can_stop()))
        core1_step();
    core1_shutdown();
    while (true)
        tight_loop_contents();
}

void mx4sio_hw_release(void) {
    /* Normally done by core1_shutdown; repeated for a Core 1 that was reset
     * without getting there. */
    mx4sio_report_removed();
    sm_stop_all();

    pio_remove_program(SDG_PIO, &sdg_reader_program, reader_offset);
    pio_remove_program(SDG_PIO, &sdg_gate_program, gate_offset);
    pio_remove_program(SDG_PIO, &sdg_writer_program, writer_offset);
    pio_sm_unclaim(SDG_PIO, reader_sm);
    pio_sm_unclaim(SDG_PIO, gate_sm);
    pio_sm_unclaim(SDG_PIO, writer_sm);
    dma_channel_abort(tx_dma);
    dma_channel_abort(rx_dma);
    dma_channel_unclaim(tx_dma);
    dma_channel_unclaim(rx_dma);
}
