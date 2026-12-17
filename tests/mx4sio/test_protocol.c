/*
 * MX4SIO protocol test: the firmware's mx4sio.c and mx4sio_card.c,
 * compiled against a byte-level hardware model (stubs/sim.h), driven by a
 * host that follows the PS2SDK mx4sio_bd driver (spi_sdcard_driver.c,
 * mx4sio.c): one SIO2 transfer per call, SEL deasserted between transfers,
 * the same command, dummy-byte and polling sequences and poll limits.
 *
 * Build and run: python3 tests/mx4sio/test_protocol.py
 */
#include "sim.h"

#include "bigmem.h"
bigmem_t bigmem;
_Alignas(8) uint8_t cache[BIGMEM_CACHE_MIN_BYTES];

#include "../../src/mx4sio/mx4sio.c"
#include "../../src/mx4sio/mx4sio_card.c"

/* ----------------------------------------------------------- concurrency */

static bool core1_initialised;
static unsigned core0_every = 1; /* SD latency: one sector per N ticks */
static unsigned tick_count;
static bool stop_on_exit;

static void sim_core1_poll(void) {
    if (!sim_core1_launched || sdg_core1_stopped)
        return;
    if (!core1_initialised) {
        core1_init();
        core1_initialised = true;
    }
    if (sdg_core1_stop && core1_can_stop()) {
        core1_shutdown();
        return;
    }
    core1_step();
}

/* Some time between bytes or transfers: both cores run */
static void sim_tick(void) {
    sim_advance_us(1);
    for (int i = 0; i < 4; ++i)
        sim_core1_poll();
    if (++tick_count % core0_every == 0)
        mx4sio_task();
    if (stop_on_exit && mx4sio_exit_requested() && mx4sio_is_running())
        mx4sio_stop();
}

/* --------------------------------------------------------------- the bus */

static uint8_t sim_clock_byte(bool selected, uint8_t mosi) {
    if (!selected || !sim.enabled)
        return 0xFF;
    const uint8_t miso = sim_dat_oeover == GPIO_OVERRIDE_NORMAL ? sim.look : 0xFF;
    /* The writer pulls before the 8th rising edge of a selected byte. */
    sim.look = sim_tx.n ? (uint8_t)(sim_fifo_pop(sim_tx.fifo, &sim_tx.n) >> 24)
                        : (uint8_t)(sim.x >> 24);
    sim_fifo_push(sim_rx.fifo, &sim_rx.n, mosi);
    sim_dma_pump();
    sim_core1_poll(); /* ~80 Core 1 cycles per byte at 24 MHz */
    return miso;
}

static unsigned transfer_gap = 2; /* ticks between transfers, at least 1 */

/* One SIO2 transfer: SEL low, n bytes back to back, SEL high */
static void sio2_transfer(const uint8_t *tx, uint8_t *rx, uint32_t n) {
    assert(n <= 256);
    for (uint32_t i = 0; i < n; ++i) {
        uint8_t b = sim_clock_byte(true, tx ? tx[i] : 0xFF);
        if (rx)
            rx[i] = b;
    }
    for (unsigned i = 0; i < transfer_gap; ++i)
        sim_tick();
}

/* Clocks while deselected (another device, or noise between operations) */
static void deselected_clocks(void) {
    static const uint8_t pad[] = {0x01, 0x42, 0x00, 0x00, 0x00};
    for (unsigned i = 0; i < sizeof(pad); ++i)
        (void)sim_clock_byte(false, pad[i]);
    for (unsigned i = 0; i < transfer_gap; ++i)
        sim_tick();
}

/* ------------------------------------------------- mx4sio_bd host model */

#define CMD0   (0 | 0x40)
#define CMD8   (8 | 0x40)
#define CMD9   (9 | 0x40)
#define CMD10  (10 | 0x40)
#define CMD12  (12 | 0x40)
#define CMD13  (13 | 0x40)
#define CMD16  (16 | 0x40)
#define CMD17  (17 | 0x40)
#define CMD18  (18 | 0x40)
#define ACMD23 (23 | 0x40)
#define CMD24  (24 | 0x40)
#define CMD25  (25 | 0x40)
#define ACMD41 (41 | 0x40)
#define CMD55  (55 | 0x40)
#define CMD58  (58 | 0x40)
#define CMD59  (59 | 0x40)
#define CMD62  (62 | 0x40)
#define OK      0
#define ERROR   1

static uint8_t write_byte(uint8_t b) {
    uint8_t r;
    sio2_transfer(&b, &r, 1);
    return r;
}
static uint8_t write_dummy(void) { return write_byte(0xFF); }

static uint8_t wait_equal(uint8_t value, uint32_t count) {
    uint8_t in = 0;
    while (count > 0 && in != value) {
        in = write_dummy();
        --count;
    }
    return in == value ? OK : ERROR;
}
static uint8_t wait_not_equal(uint8_t value, uint32_t count) {
    uint8_t in = value;
    while (count > 0 && in == value) {
        in = write_dummy();
        --count;
    }
    return in;
}
static uint8_t seen_dresp; /* first data response token (xxx0sss1) polled */
static uint8_t wait_equal_masked(uint8_t value, uint8_t mask, uint32_t count) {
    uint8_t in = 0;
    seen_dresp = 0;
    while (count > 0 && in != value) {
        in = write_dummy() & mask;
        if (!seen_dresp && (in & 0x11) == 0x01)
            seen_dresp = in;
        --count;
    }
    return in;
}
static void rx_pio(uint8_t *buf, uint32_t size) {
    while (size) {
        uint32_t n = size > 256 ? 256 : size;
        sio2_transfer(NULL, buf, n);
        buf += n;
        size -= n;
    }
}
static void tx_pio(const uint8_t *buf, uint32_t size) {
    while (size) {
        uint32_t n = size > 256 ? 256 : size;
        sio2_transfer(buf, NULL, n);
        buf += n;
        size -= n;
    }
}

static bool host_crc; /* send real CRC16 with written blocks */
static uint8_t corrupt_crc_block = 0xFF;

static uint8_t send_cmd(uint8_t cmd, uint32_t arg) {
    if (cmd != CMD12 && cmd != CMD0)
        write_dummy();
    uint8_t packet[] = {cmd, arg >> 24, arg >> 16, arg >> 8, arg, 0};
    packet[5] = sdg_crc7(packet, 5);
    tx_pio(packet, sizeof(packet));
    if (cmd == CMD12)
        write_dummy();
    uint8_t response = wait_not_equal(0xFF, 100);
    if (cmd != CMD9 && cmd != CMD10 && cmd != CMD13 && cmd != CMD18 && cmd != CMD25)
        write_dummy();
    return response;
}
static uint8_t send_cmd_recv_data(uint8_t cmd, uint32_t arg, uint8_t *data, size_t size) {
    write_dummy();
    uint8_t packet[] = {cmd, arg >> 24, arg >> 16, arg >> 8, arg, 0};
    packet[5] = sdg_crc7(packet, 5);
    tx_pio(packet, sizeof(packet));
    uint8_t response = wait_not_equal(0xFF, 100);
    if (response != 0xFF)
        rx_pio(data, size);
    write_dummy();
    return response;
}
static uint8_t read_register(uint8_t *buf, uint32_t len) {
    uint8_t r = wait_equal(0xFE, 2000);
    if (r == OK)
        rx_pio(buf, len);
    return r;
}
static uint16_t read_status_register(void) {
    uint16_t r = (uint16_t)(send_cmd(CMD13, 0) << 8);
    r |= write_dummy();
    write_dummy();
    return r;
}

static uint32_t host_sectors;

static int init_card(void) {
    for (int i = 0; i < 16; ++i)
        write_dummy();
    uint8_t r;
    int timeout = 50;
    do {
        r = send_cmd(CMD0, 0);
    } while (r != 0x01 && --timeout);
    if (!timeout)
        return ERROR;
    uint8_t buf[6];
    r = send_cmd_recv_data(CMD8, 0x1AA, buf, sizeof(buf));
    if (r != 0x01 || buf[2] != 0x01 || buf[3] != 0xAA)
        return ERROR;
    for (int i = 0; i < 0xFFF; ++i) {
        if (send_cmd(CMD55, 0) != 0x01)
            return ERROR;
        r = send_cmd(ACMD41, 0x40000000);
        if (r == 0)
            break;
    }
    if (r != 0)
        return ERROR;
    r = send_cmd_recv_data(CMD58, 0, buf, sizeof(buf));
    if (r != 0 || !(buf[0] & 0x40))
        return ERROR;
    return OK;
}

static int get_card_info(uint8_t cid_out[16]) {
    uint8_t reg[18];
    if (send_cmd(CMD9, 0) != 0)
        return ERROR;
    uint8_t r = read_register(reg, sizeof(reg));
    write_dummy();
    if (r != OK || (reg[0] >> 6) != 1)
        return ERROR;
    uint32_t c_size = ((uint32_t)(reg[7] & 0x3F) << 16) | (reg[8] << 8) | reg[9];
    host_sectors = (c_size + 1) * 1024;
    if (sdg_crc16(reg, 16) != (uint16_t)(reg[16] << 8 | reg[17]))
        return ERROR;
    if (send_cmd(CMD10, 0) != 0)
        return ERROR;
    r = read_register(reg, sizeof(reg));
    write_dummy();
    if (r != OK)
        return ERROR;
    memcpy(cid_out, reg, 16);
    return OK;
}

/* spisd_read: CMD18, 2 x 256 by DMA + CRC16 and the next token by PIO */
static uint16_t host_read(uint32_t sector, uint8_t *buf, uint16_t count) {
    uint16_t done = 0;
    if (wait_equal(0xFF, 4000) != OK)
        return 0;
    if (send_cmd(CMD18, sector) != 0)
        return 0;
    if (wait_equal(0xFE, 100000) != OK)
        return 0;
    while (done < count) {
        uint8_t tail[3];
        sio2_transfer(NULL, buf + done * 512, 256);
        sio2_transfer(NULL, buf + done * 512 + 256, 256);
        sio2_transfer(NULL, tail, 3);
        uint16_t crc = sdg_crc16(buf + done * 512, 512);
        assert(crc == (uint16_t)(tail[0] << 8 | tail[1]));
        /* The SDK ISR compares the raw SIO2 byte against 0xFE. A wire
         * byte of 0x7F satisfies that check because SIO2 reverses the bits. */
        uint8_t token_ok = tail[2] == 0x7F ? OK : wait_equal(0xFE, 4000);
        ++done;
        if (token_ok != OK)
            break;
    }
    send_cmd(CMD12, 0);
    return done;
}

/* spisd_write: ACMD23, CMD25, token, 2 x 256 by DMA, CRC, response, busy */
static uint8_t last_dresp;
static uint16_t host_write(uint32_t sector, const uint8_t *buf, uint16_t count) {
    uint16_t done = 0;
    if (wait_equal(0xFF, 4000) != OK)
        return 0;
    send_cmd(CMD55, 0);
    send_cmd(ACMD23, count);
    uint8_t r = send_cmd(CMD25, sector);
    write_dummy();
    write_dummy();
    write_dummy();
    if (r != 0)
        return 0;
    write_byte(0xFC);
    bool abort = false;
    while (!abort) {
        const uint8_t *block = buf + done * 512;
        tx_pio(block, 512);
        if (host_crc) {
            uint16_t crc = sdg_crc16(block, 512);
            if (done == corrupt_crc_block)
                crc ^= 1;
            write_byte((uint8_t)(crc >> 8));
            write_byte((uint8_t)crc);
        } else {
            write_dummy();
            write_dummy();
        }
        ++done;
        const uint8_t polled = wait_equal_masked(0x5, 0x1F, 10);
        last_dresp = seen_dresp;
        if (polled != 0x5)
            abort = true;
        if (wait_equal(0xFF, 0x80000) != OK)
            abort = true;
        if (done < count && !abort)
            write_byte(0xFC);
        else
            break;
    }
    /* spisd_write_multi_end */
    r = write_byte(0xFD);
    assert(r != 0); /* not busy */
    write_dummy();
    write_dummy();
    assert(wait_equal(0xFF, 0x800000) == OK);
    write_dummy();
    write_dummy();
    write_dummy();
    return abort ? (uint16_t)(done - 1) : done;
}

/* ------------------------------------------------------------------ tests */

static void fill_disk(void) {
    for (uint32_t s = 0; s < SIM_SECTORS; ++s)
        for (uint32_t i = 0; i < 512; ++i)
            sim_disk[s][i] = (uint8_t)(s * 31u + i * 7u + (s >> 8));
}

static void start(void) {
    memset(&sim, 0, sizeof(sim));
    sim.x = ~0u;
    sim.look = 0xFF;
    core1_initialised = false;
    assert(mx4sio_start());
    for (int i = 0; i < 4; ++i)
        sim_tick(); /* Core 1 initialises */
    assert(core1_initialised && sim_dat_oeover == GPIO_OVERRIDE_NORMAL);
    assert(sim_ack_driven_low); /* card present */
}

static void stop(void) {
    mx4sio_stop();
    assert(!mx4sio_is_running());
    assert(sdg_core1_stopped); /* stopped at a block boundary, not reset */
    assert(!sim.enabled && sim_dat_oeover == GPIO_OVERRIDE_LOW);
    assert(!sim_ack_driven_low && sim_ack_oeover == GPIO_OVERRIDE_LOW); /* removed */
    assert(!sim_dma[0].claimed && !sim_dma[1].claimed);
    static const uint8_t zero[sizeof(bigmem.mx4sio)];
    assert(memcmp(bigmem.mx4sio, zero, sizeof(zero)) == 0);
    sim.claimed = 0;
}

static uint8_t rbuf[64 * 512], wbuf[64 * 512];

static void test_init_and_registers(void) {
    uint8_t cid[16];
    /* mx4sio_bd module_start: 4 bytes read after boot, before any command */
    rx_pio(rbuf, 4);
    assert(init_card() == OK);
    assert(get_card_info(cid) == OK);
    assert(host_sectors == (SIM_SECTORS & ~1023u));
    assert(memcmp(cid, sim_cid, 15) == 0 && cid[15] == sdg_crc7(sim_cid, 15));
    assert(read_status_register() == 0);
    printf("  init, CSD, CID, CMD13\n");
}

static void check_read(uint32_t sector, uint16_t count) {
    memset(rbuf, 0xAA, (size_t)count * 512);
    assert(host_read(sector, rbuf, count) == count);
    for (uint16_t i = 0; i < count; ++i)
        assert(memcmp(rbuf + i * 512, sim_disk[sector + i], 512) == 0);
}

static void test_reads(void) {
    mx4sio_status_t st;
    mx4sio_get_status(&st);
    uint32_t before = st.blocks_read;
    check_read(0, 1);
    check_read(100, 8);
    deselected_clocks();
    check_read(SIM_SECTORS - 4, 4); /* last sectors: CMD12 stops the stream */
    core0_every = 40;               /* slow SD: tokens are polled */
    check_read(2000, 6);
    core0_every = 1;
    mx4sio_get_status(&st);
    assert(st.blocks_read == before + 19); /* a block cut off by CMD12 does not count */
    printf("  CMD18 multi-block reads, CMD12, slow SD, clocks while deselected\n");
}

static void test_writes(void) {
    for (uint32_t i = 0; i < sizeof(wbuf); ++i)
        wbuf[i] = (uint8_t)(i * 13u + 5u);
    mx4sio_status_t st;
    mx4sio_get_status(&st);
    const uint32_t written = st.blocks_written;
    sim_sd_writes = 0;
    assert(host_write(300, wbuf, 1) == 1);
    assert(host_write(310, wbuf, 16) == 16);
    deselected_clocks();
    core0_every = 25; /* slow SD: busy is polled */
    assert(host_write(400, wbuf, 5) == 5);
    core0_every = 1;
    assert(sim_sd_writes == 22 && sim_write_log[0] == 300 && sim_write_log[1] == 310 &&
           sim_write_log[16] == 325 && sim_write_log[17] == 400);
    assert(memcmp(sim_disk[300], wbuf, 512) == 0);
    for (int i = 0; i < 16; ++i)
        assert(memcmp(sim_disk[310 + i], wbuf + i * 512, 512) == 0);
    check_read(310, 16);
    mx4sio_get_status(&st);
    assert(st.blocks_written == written + 22 && st.write_errors == 0);
    assert(read_status_register() == 0);
    printf("  CMD25 multi-block writes, stop token, busy, readback\n");
}

static void test_write_errors(void) {
    mx4sio_status_t st;
    /* SD write fails: that block was already accepted (the response is
     * polled long before the sector is written), the next one is rejected
     * and CMD13 reports the error. */
    sim_fail_write = 502;
    assert(host_write(500, wbuf, 6) == 3);
    assert(last_dresp == 0x0D);
    sim_fail_write = -1;
    assert(read_status_register() == 0x0004);
    assert(read_status_register() == 0);
    mx4sio_get_status(&st);
    assert(st.write_errors == 1);

    /* The driver can count a final block before programming fails.
     * Do not let a new write stream silently continue after that error. */
    sim_fail_sync = true;
    assert(host_write(510, wbuf, 1) == 1);
    sim_fail_sync = false;
    assert(host_write(511, wbuf, 1) == 0);
    assert(read_status_register() == 0x0004);
    assert(host_write(511, wbuf, 1) == 1);

    /* CRC on (CMD59): a corrupted block is answered "CRC error" */
    assert(send_cmd(CMD59, 1) == 0);
    host_crc = true;
    corrupt_crc_block = 1;
    assert(host_write(600, wbuf, 3) == 1 && last_dresp == 0x0B);
    corrupt_crc_block = 0xFF;
    assert(read_status_register() == 0x0004);
    assert(host_write(600, wbuf, 3) == 3);
    host_crc = false;
    assert(send_cmd(CMD59, 0) == 0);

    /* Out of range */
    assert(send_cmd(CMD24, SIM_SECTORS) == 0x20);
    assert(send_cmd(CMD17, SIM_SECTORS) == 0x20);
    assert(host_write((SIM_SECTORS & ~1023u) - 2, wbuf, 4) == 2 && last_dresp == 0x0D);
    assert(read_status_register() == 0);

    /* Read error: error token instead of the data token */
    sim_fail_read = 700;
    assert(wait_equal(0xFF, 4000) == OK);
    assert(send_cmd(CMD18, 700) == 0);
    assert(wait_not_equal(0xFF, 100000) == SDG_TOKEN_ERROR);
    send_cmd(CMD12, 0);
    sim_fail_read = -1;
    check_read(700, 2);
    printf("  write failure, CRC error, address errors, read error token\n");
}

static void test_single_block(void) {
    /* Not used by mx4sio_bd, but part of the card */
    assert(send_cmd(CMD24, 42) == 0);
    write_byte(SDG_TOKEN_START);
    tx_pio(wbuf + 512, 512);
    write_dummy();
    write_dummy();
    assert(wait_equal_masked(0x5, 0x1F, 10) == 0x5);
    assert(wait_equal(0xFF, 0x80000) == OK);
    write_dummy();
    assert(memcmp(sim_disk[42], wbuf + 512, 512) == 0);
    write_dummy();
    uint8_t packet[] = {CMD17, 0, 0, 0, 42, 0};
    packet[5] = sdg_crc7(packet, 5);
    tx_pio(packet, sizeof(packet));
    assert(wait_not_equal(0xFF, 100) == 0);
    assert(read_register(rbuf, 514) == OK);
    write_dummy();
    assert(memcmp(rbuf, wbuf + 512, 512) == 0);
    printf("  CMD24 and CMD17\n");
}

static void test_exit_command(void) {
    assert(send_cmd(CMD62, 0x12345678) == R1_ILLEGAL);
    assert(!mx4sio_exit_requested());
    stop_on_exit = true; /* Core 0 acts on the request at the earliest opportunity. */
    assert(send_cmd(CMD62, SDGECKO_EXIT_ARG) == 0);
    stop_on_exit = false;
    assert(!mx4sio_is_running());
    assert(mx4sio_exit_requested());
    stop();
    start();
    const uint32_t arg = SDGECKO_EXIT_ARG;
    uint8_t packet[] = {CMD62, (uint8_t)(arg >> 24), (uint8_t)(arg >> 16), (uint8_t)(arg >> 8), (uint8_t)arg, 0};
    packet[5] = sdg_crc7(packet, 5);
    tx_pio(packet, sizeof(packet));
    assert(!mx4sio_exit_requested());
    sim_advance_us(EXIT_DRAIN_US);
    sim_tick();
    assert(mx4sio_exit_requested());
    printf("  CMD62 response before exit and bounded drain without host clocks\n");
}

static void test_reinit_after_stop(void) {
    stop();
    start();
    assert(!mx4sio_exit_requested());
    assert(init_card() == OK);
    check_read(5, 3);
    /* Stop with a write in progress: the accepted block reaches the SD */
    assert(wait_equal(0xFF, 4000) == OK);
    assert(send_cmd(CMD25, 800) == 0);
    core0_every = 1000000; /* Core 0 does not get to write it */
    write_byte(SDG_TOKEN_MULTI);
    tx_pio(wbuf, 512);
    write_dummy();
    write_dummy();
    assert(wait_equal_masked(0x5, 0x1F, 10) == 0x5);
    assert(sdg_wbuf.state == SDG_WBUF_PENDING);
    core0_every = 1;
    memset(sim_disk[800], 0, 512);
    stop();
    assert(memcmp(sim_disk[800], wbuf, 512) == 0);
    printf("  stop and restart, stop with a block pending\n");
}

int main(void) {
    fill_disk();
    start();
    test_init_and_registers();
    test_reads();
    test_writes();
    test_write_errors();
    test_single_block();
    /* Recovery as in spisd_recover: flush, then re-initialise */
    rx_pio(rbuf, 256);
    assert(init_card() == OK);
    transfer_gap = 1; /* shortest gap: one tick for the SIO2 transfer setup */
    check_read(1234, 5);
    assert(host_write(1300, wbuf, 4) == 4);
    transfer_gap = 2;
    test_exit_command();
    test_reinit_after_stop();
    stop();
    printf("MX4SIO protocol: all tests passed\n");
    return 0;
}
