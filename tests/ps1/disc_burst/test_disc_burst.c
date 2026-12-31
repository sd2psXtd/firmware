/* Host test of READ_SECTORS_BURST: the reference client (ps1-mmce-speed) and the
 * ps1-mmce SDK against the firmware's command handlers, byte by byte. Core 0 and Core 1 are
 * threads; the bus below stands for SIO0 and the PIO backend and enforces their
 * contract: a byte is acknowledged once the next response is queued, and a
 * burst is only armed between two bytes. */
#include <assert.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "pico.h"
#include "bigmem.h"
#include "disc_burst.h"
#include "link.h"
#include "mmce/mmce.h"
#include "mmce/mmce_disc.h"
#include "mmce/mmce_fs.h"
#include "ps1/card_emu/ps1_mc_internal.h"
#include "ps1/mmce/ps1_mmce_fs.h"
#include "ps1/mmce/ps1_mmce_fs_commands.h"
#include "ps1/mmce/ps1_mmce_fs_disc.h"
#include "ps1/mmce/ps1_mmce_fs_sound.h"

#if WITH_PSRAM
bigmem_t bigmem;
_Alignas(8) uint8_t cache[BIGMEM_CACHE_MIN_BYTES];
#endif
volatile int ps1_mc_reset;
atomic_bool ps1_mc_exit_request;
volatile bool ps1_card_active;

/* ---- Bus ---- */
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t changed = PTHREAD_COND_INITIALIZER;
static int command_byte = -1;  /* clocked, not yet consumed by Core 1 */
static const uint8_t *burst_data;
static uint32_t burst_length;
static bool burst_armed, burst_clocked, selected_edge;
static unsigned bursts_seen, skew;
static uint8_t burst_clock;
static bool wired, dma_active;  /* a wired controller slows SCK down; a DMA makes SCK pause */

static struct timespec deadline(void) {
    struct timespec t;
    clock_gettime(CLOCK_REALTIME, &t);
    t.tv_sec += 2;
    return t;
}
#define WAIT_UNTIL(condition, failed) do { \
    struct timespec limit = deadline(); \
    while (!(condition)) \
        if (pthread_cond_timedwait(&changed, &lock, &limit)) { failed; } \
} while (0)

static uint8_t recv_mc(uint8_t *cmd) {
    uint8_t result = PS1_RECEIVE_OK;
    pthread_mutex_lock(&lock);
    while (command_byte < 0 && !ps1_mc_reset && !ps1_mc_exit_request)
        pthread_cond_wait(&changed, &lock);
    if (ps1_mc_exit_request) result = PS1_RECEIVE_EXIT;
    else if (ps1_mc_reset) result = PS1_RECEIVE_RESET;
    else {
        *cmd = (uint8_t)command_byte;
        command_byte = -1;
        pthread_cond_broadcast(&changed);
    }
    pthread_mutex_unlock(&lock);
    return result;
}
static uint8_t receive_first(uint8_t *cmd) {
    pthread_mutex_lock(&lock);
    while (!selected_edge && !ps1_mc_exit_request) pthread_cond_wait(&changed, &lock);
    selected_edge = false;
    ps1_mc_reset = 0;
    pthread_mutex_unlock(&lock);
    return ps1_mc_exit_request ? PS1_RECEIVE_EXIT : recv_mc(cmd);
}
/* The real FIFO holds eight; the stream of READ_AT relies on that. */
static uint8_t queue[8];
static unsigned queued;
static void respond(uint8_t ch) {
    pthread_mutex_lock(&lock);
    while (queued == 8 && ps1_card_active) pthread_cond_wait(&changed, &lock);
    if (ps1_card_active) queue[queued++] = ch;
    pthread_cond_broadcast(&changed);
    pthread_mutex_unlock(&lock);
}
static bool burst_arm(const void *data, uint32_t length, uint8_t clock) {
    bool active;
    pthread_mutex_lock(&lock);
    active = ps1_card_active;
    if (active) {
        assert(!queued && command_byte < 0 && !burst_armed);
        assert(length % 4 == 0 && length >= 12 && (uintptr_t)data % 4 == 0);
        burst_data = data;
        burst_length = length;
        burst_clock = clock;
        assert(!clock || clock == PS1_BURST_SLOW || clock >= (PS1_BURST_SLOW | PS1_BURST_FALLING));
        assert(!(dma_active && (clock & PS1_BURST_EARLY)));
        burst_clocked = false;
        burst_armed = true;
        pthread_cond_broadcast(&changed);
    }
    pthread_mutex_unlock(&lock);
    return active;
}
static bool burst_wait(void) {
    bool complete;
    pthread_mutex_lock(&lock);
    while (!burst_clocked && ps1_card_active) pthread_cond_wait(&changed, &lock);
    complete = burst_clocked && ps1_card_active;
    burst_armed = false;
    pthread_mutex_unlock(&lock);
    return complete;
}
static void fast_ack(void) {}
static ps1_memory_card_backend_t backend = {
    .recv_mc = recv_mc, .receive_first = receive_first, .respond = respond, .mmce_fast_ack = fast_ack,
    .burst_arm = burst_arm, .burst_wait = burst_wait,
};
ps1_memory_card_backend_t *ps1_card_backend_get(void) { return &backend; }

/* ---- Console side ---- */
link_gaps_t link_gaps;
static uint16_t reload_now;
void link_select(unsigned slot) {
    assert(!slot);
    pthread_mutex_lock(&lock);
    command_byte = -1;
    queued = 0;
    reload_now = 0x88;
    ps1_card_active = true;
    selected_edge = true;
    pthread_cond_broadcast(&changed);
    pthread_mutex_unlock(&lock);
}
void link_deselect(void) {
    pthread_mutex_lock(&lock);
    ps1_card_active = false;
    ps1_mc_reset = 1;
    command_byte = -1;
    queued = 0;
    burst_armed = false;
    skew = 0;
    pthread_cond_broadcast(&changed);
    pthread_mutex_unlock(&lock);
    usleep(300); /* the worker leaves its command, as during the 100 us gap */
}
void link_reload(uint16_t reload) { reload_now = reload; }
int link_xfer(uint8_t tx, uint8_t *rx, int ack) {
    int error = 0;
    pthread_mutex_lock(&lock);
    *rx = 0xff;
    if (queued) {
        *rx = queue[0];
        memmove(queue, queue + 1, --queued);
    }
    /* Eight unread command bytes fit into the FIFO; the stream commands use that. */
    if (burst_armed) { ++skew; pthread_mutex_unlock(&lock); return 0; }   /* clocks into the burst */
    if (command_byte < 0) command_byte = tx;
    pthread_cond_broadcast(&changed);
    if (ack) {
        WAIT_UNTIL(queued || burst_armed, error = -3; break);
        /* status and length bytes are consumed one by one before a burst */
    }
    pthread_mutex_unlock(&lock);
    return error;
}
/* What the console would sample; reload 4 with LINK_LOOP_FAST stands for a phantom bit per byte. */
static void sample(uint8_t *wire, uint32_t bytes, uint16_t reload) {
    for (uint32_t i = 0; i < bytes; ++i) {
        uint32_t at = i + skew;
        wire[i] = at < burst_length ? burst_data[at] : 0xff;
        if (reload == 4 && i) wire[i] = (uint8_t)(wire[i] << 1);
    }
}
/* SCK pulses the card misses after a rest, 99: it never sees one. As measured with a wired controller. */
static unsigned missed(uint16_t reload) {
    static unsigned flicker;
    if (!wired || reload >= 12) return 0;
    if (!(burst_clock & PS1_BURST_SLOW) || reload < 5) return 99;
    return reload == 5 ? 2 : reload < 8 ? 1 : reload == 8 ? ++flicker & 1 : 0;
}
/* The same bit by bit: burst_clock against what the wiring does. False: the card waits for more clocks. */
static bool sample_slow(uint8_t *wire, uint32_t bytes, uint16_t reload) {
    unsigned early = burst_clock & PS1_BURST_EARLY, late = missed(reload), lead = early ? PS1_BURST_LEAD * 8 : 0;
    uint32_t bits = lead + burst_length * 8, first = early;
    if ((burst_clock & PS1_BURST_FALLING) && (!wired || reload >= 10)) ++first;   /* so fast that it hits the bit before */
    memset(wire, 0, bytes);
    for (uint32_t i = 0; i < bytes * 8; ++i) {
        uint32_t at = first + (i > late ? i - late : 0);
        unsigned bit = at < lead ? 0 : at >= bits ? 1 : burst_data[(at - lead) / 8] >> ((at - lead) % 8) & 1;
        wire[i / 8] |= (uint8_t)(bit << i % 8);
    }
    return bytes * 8 + early >= bits + late;
}
int link_burst(uint32_t *data, uint32_t words, uint32_t seed, int loop, uint16_t speed, uint16_t after, link_sums_t *sums) {
    int error = 0;
    uint16_t reload = speed & 0xfffu;
    pthread_mutex_lock(&lock);
    assert(burst_armed);
    ++bursts_seen;
    uint32_t bytes = words * 4 + 8;
    uint32_t *wire = malloc(bytes);
    bool all = true;
    if (wired || burst_clock) all = sample_slow((uint8_t *)wire, bytes, reload);
    else sample((uint8_t *)wire, bytes, loop == LINK_LOOP_FAST ? reload : 0);
    memcpy(data, wire, words * 4);
    sums->a = seed;
    sums->b = 0;
    for (uint32_t i = 0; i < words; ++i) sums->b += sums->a += wire[i];
    if (speed & 0x3000u) sums->b -= seed;   /* the zero word before the data */
    sums->wire_a = wire[words];
    sums->wire_b = wire[words + 1];
    free(wire);
    if (!all || (!burst_clock && bytes + skew < burst_length)) { pthread_mutex_unlock(&lock); return -3; } /* the device still has data: no /ACK */
    burst_clocked = true;
    pthread_cond_broadcast(&changed);
    WAIT_UNTIL(queued, error = -3; break);
    reload_now = after;
    pthread_mutex_unlock(&lock);
    return error;
}
void link_cut(uint32_t *data, uint32_t words, uint32_t seed, uint16_t reload) {
    (void)seed;
    pthread_mutex_lock(&lock);
    sample((uint8_t *)data, words * 4, reload);
    pthread_mutex_unlock(&lock);
}
int link_dma_active(void) { return dma_active; }
void icache_replace(void) {}

static int sdk_select(void *ctx, unsigned slot) { (void)ctx; link_select(slot); return 0; }
static int sdk_xfer(void *ctx, uint8_t tx, uint8_t *rx, int ack) { (void)ctx; return link_xfer(tx, rx, ack); }
static void sdk_deselect(void *ctx) { (void)ctx; link_deselect(); }
static void sdk_wait(void *ctx, uint32_t us) { (void)ctx; usleep(us); }
static int sdk_baud(void *ctx, uint16_t reload) { (void)ctx; link_reload(reload); return 0; }
static const sio_bus_t bus = {.set_baud = sdk_baud, .select = sdk_select, .xfer = sdk_xfer, .deselect = sdk_deselect, .wait_us = sdk_wait};

/* ---- Cores ---- */
static atomic_bool stop;
static void *core0(void *unused) {
    (void)unused;
    while (!stop) { ps1_mmce_fs_run(); usleep(20); }
    return 0;
}
static void *core1(void *unused) {
    (void)unused;
    while (!ps1_mc_exit_request) {
        uint8_t ch;
        if (receive_first(&ch) != PS1_RECEIVE_OK || ch != 0x81) continue;
        respond(8);
        if (recv_mc(&ch) == PS1_RECEIVE_OK && ch == 0x28) ps1_mmce_fs_command();
    }
    return 0;
}

/* ---- Tests ---- */
enum { TRACK1 = 40, SECTORS = 50, RAW = 2352 };
static uint8_t expected(uint32_t lba, uint32_t i) { /* run.sh */
    return (uint8_t)(lba < TRACK1 ? lba * 7 + i : (lba - TRACK1) * 7 + i + 0x40);
}
static uint32_t memory[1 + SECTORS * RAW / 4], *const buffer = memory + 1;   /* clock modes use the word before a piece */
static int same(uint32_t lba, uint32_t count, uint8_t format) {
    static const uint16_t size[] = {2048, 2340, 2352, 2328}, start[] = {24, 12, 0, 24};
    const uint8_t *data = (const uint8_t *)buffer;
    for (uint32_t s = 0; s < count; ++s)
        for (uint32_t i = 0; i < size[format]; ++i)
            if (data[s * size[format] + i] != expected(lba + s, start[format] + i)) return 0;
    return 1;
}
static disc_burst_t burst;
extern volatile unsigned sd_posix_delay_us;
static int burst_read(uint32_t lba, uint16_t count, uint8_t format, uint8_t *result) {
    memset(memory, 0xee, sizeof memory);
    int error = disc_burst_read(&burst, lba, count, format, buffer, result);
    assert(memory[0] == 0xeeeeeeee);
    return error;
}

/* Sound window: sector n is what the encoder makes of the sectors 4n to 4n + 3, silent where they are not of the audio track. */
enum { SOUND = PS1_MMCE_FS_DISC_SOUND_WINDOW, SOUND_SECTORS = (SECTORS + 3) / 4 };
static int sounds(uint32_t first, uint32_t count) {
    static ps1_mmce_fs_sound_t state;
    static uint8_t raw[RAW] __attribute__((aligned(2))), sector[2340];
    const uint8_t *data = (const uint8_t *)buffer;
    memset(&state, 0, sizeof state);
    for (uint32_t n = first; n < first + count; ++n, data += 2340) {
        const uint32_t time = 4 * n + 150;
        memset(sector, 0, sizeof sector);
        sector[1] = (uint8_t)(time / 75 % 60); sector[2] = (uint8_t)(time % 75 / 10 << 4 | time % 75 % 10); sector[3] = 2;
        sector[6] = sector[10] = 0x64; sector[7] = sector[11] = 1;
        for (uint32_t q = 0; q < 4; ++q) {
            const uint32_t lba = 4 * n + q;
            for (uint32_t i = 0; i < RAW; ++i) raw[i] = lba >= TRACK1 && lba < SECTORS ? expected(lba, i) : 0;
            ps1_mmce_fs_sound_encode(&state, (const int16_t *)(const void *)raw, q, sector + 12);
        }
        if (memcmp(sector, data, sizeof sector)) return 0;
    }
    return 1;
}

int main(void) {
    pthread_t t0, t1;
    uint8_t disc, file, view, result;
    uint32_t got;
    ps1_mmce_fs_init();
    pthread_create(&t0, 0, core0, 0);
    pthread_create(&t1, 0, core1, 0);
    assert(!mmce_fs_open_disc(&bus, 0, "g.mmcd", &disc, &result) && !result);
    disc_burst_init(&burst, &bus, disc, 0x12);

    /* READ_NEXT_BURST before any READ_SECTORS_BURST: refused */
    static const uint8_t first_next[] = {0x81, 0x28, 0x1a, 0xa5, 0x10, 0, 0};
    uint8_t reply = 0;
    link_select(0);
    for (unsigned i = 0; i < sizeof first_next; ++i) assert(!link_xfer(first_next[i], &reply, 1) && (i < 3 || reply == (i == 5 ? 2 : i == 6 ? MMCE_FS_RESULT_INVALID : 0)));
    link_deselect();

    /* every format and piece size, single and multiple sectors, across tracks */
    static const uint16_t pieces[] = {256, 260, 512, 1024, 2048, 2352, 4096};
    for (unsigned p = 0; p < sizeof pieces / sizeof pieces[0]; ++p)
        for (uint8_t format = 0; format < 4; ++format)
            for (uint32_t lba = 0; lba < TRACK1; lba += 3)
                for (uint16_t count = 1; count <= 9 && lba + count <= TRACK1; count += 4) {
                    burst.piece = pieces[p];
                    if (burst_read(lba, count, format, &result) || !same(lba, count, format)) {
                        printf("piece %u format %u lba %u x%u: result %u\n", pieces[p], format, lba, count, result);
                        return 1;
                    }
                }
    burst.piece = 2048;
    assert(!burst_read(0, SECTORS, 2, &result) && same(0, SECTORS, 2));
    assert(!burst.bad_checksum && !burst.bad_link && !burst.fallback_sectors && !burst.level);
    assert(burst.short_requests > burst.requests / 4);

    /* sector by sector with READ_NEXT_BURST, up to 15 sectors further; another client in between shows in the sums */
    disc_burst_t other;
    burst.piece = 256;
    disc_burst_init(&other, &bus, disc, 0x12);
    for (uint32_t step = 0; step <= 16; ++step) {
        uint32_t before = burst.short_requests, reads = 0;
        burst.busy = 0;
        assert(!burst_read(0, 1, 1, &result));
        for (uint32_t lba = step; lba < TRACK1 && reads < 20; lba += step, ++reads)
            assert(!burst_read(lba, 1, 1, &result) && same(lba, 1, 1));
        assert(step == 16 ? burst.short_requests - before <= burst.busy : burst.short_requests - before >= reads);
    }
    assert(!burst.bad_checksum && !burst.bad_link);
    for (uint32_t lba = 0; lba < 30; ++lba) {
        assert(!burst_read(lba, 1, 0, &result) && same(lba, 1, 0));
        assert(!disc_burst_read(&other, 35 - lba / 2, 1, 0, buffer, &result) && same(35 - lba / 2, 1, 0));
    }
    printf("two clients: %u and %u wrong pieces, none unnoticed\n", burst.bad_checksum + burst.bad_link, other.bad_checksum + other.bad_link);
    assert(burst.bad_checksum + burst.bad_link > 20);
    disc_burst_init(&burst, &bus, disc, 0x12);
    burst.piece = 2048;

    /* the sound of the audio track: in a row, one by one as a player asks, from anywhere, with other sectors in between */
    for (unsigned p = 0; p < sizeof pieces / sizeof pieces[0]; ++p) {
        burst.piece = pieces[p];
        assert(!burst_read(20, 1, 1, &result) && same(20, 1, 1));
        assert(!burst_read(SOUND, SOUND_SECTORS, 1, &result) && sounds(0, SOUND_SECTORS));
        assert(!burst_read(20, 1, 1, &result) && same(20, 1, 1));
        assert(!burst_read(SOUND + 10, 1, 1, &result) && sounds(10, 1));
        assert(!burst_read(SOUND + 11, 2, 1, &result) && !sounds(11, 2));   /* it went on from there */
        assert(!mmce_fs_read_sectors(&bus, 0, disc, 41, 1, MMCE_FS_SECTOR_RAW, (uint8_t *)buffer, &got, &result) && same(41, 1, 2));
        assert(!burst_read(SOUND + 11, 1, 1, &result) && sounds(11, 1));   /* read ahead took its place: from the start again */
        assert(!mmce_fs_read_sectors(&bus, 0, disc, 41, 1, MMCE_FS_SECTOR_RAW, (uint8_t *)buffer, &got, &result) && same(41, 1, 2));
    }
    burst.piece = 2048;
    assert(burst_read(SOUND + SOUND_SECTORS, 1, 1, &result) == DISC_BURST_DEVICE && result == MMCE_FS_RESULT_RANGE);
    assert(burst_read(SOUND, 1, 2, &result) == DISC_BURST_DEVICE && result == MMCE_FS_RESULT_INVALID);

    /* refusals */
    assert(burst_read(SECTORS - 1, 2, 2, &result) == DISC_BURST_DEVICE && result == MMCE_FS_RESULT_RANGE);
    assert(same(SECTORS - 1, 1, 2));
    assert(burst_read(TRACK1 - 1, 2, 0, &result) == DISC_BURST_DEVICE && result == MMCE_FS_RESULT_INVALID);
    burst.piece = 128;
    assert(burst_read(0, 1, 0, &result) == DISC_BURST_DEVICE && result == MMCE_FS_RESULT_INVALID);
    burst.piece = 2048;
    /* only for the disc: a file handle, a view and a closed handle are rejected */
    assert(!mmce_fs_open_file(&bus, 0, MMCE_FS_OPEN_READ, "g.cue", &file, &result) && !result);
    assert(!mmce_fs_open_disc_blob(&bus, 0, disc, "SECT", MMCE_FS_BLOB_READ, &view, &result) && !result);
    uint8_t const others[] = {file, view, 4, 0};
    for (unsigned i = 0; i < sizeof others; ++i) {
        burst.handle = others[i];
        assert(burst_read(0, 1, 0, &result) == DISC_BURST_DEVICE && result == MMCE_FS_RESULT_BAD_HANDLE);
    }
    disc_burst_init(&burst, &bus, disc, 0x12);

    /* every fault is noticed and repaired; the data is right in the end */
    for (disc_fault = 1; disc_fault < DISC_FAULTS; ++disc_fault)
        for (uint16_t piece = 512; piece <= 2048; piece *= 2) {
            disc_burst_init(&burst, &bus, disc, 0x12);
            burst.piece = piece;
            disc_fault_every = 4;
            disc_fault_hits = disc_fault_served = 0;
            for (uint32_t lba = 0; lba < 30; ++lba)
                assert(!burst_read(lba, 3, 0, &result) && same(lba, 3, 0));
            printf("fault %u piece %u: %u hits, %u bad checksums, %u link errors, %u by READ_SECTORS\n", disc_fault, piece,
                   disc_fault_hits, burst.bad_checksum, burst.bad_link, burst.fallback_sectors);
            assert(disc_fault_hits > 5);
            /* a wrong request can also be answered BUSY: only a served one shows */
            unsigned shown = disc_fault <= DISC_FAULT_PIECE ? disc_fault_served : disc_fault_hits;
            if (disc_fault != DISC_FAULT_PIECE || piece < 2048) assert(burst.bad_checksum + burst.bad_link >= shown);
        }
    /* a hopeless link ends in READ_SECTORS, and the data is still right */
    disc_fault = DISC_FAULT_NOISE;
    disc_fault_every = 1;
    disc_burst_init(&burst, &bus, disc, 0x12);
    assert(!burst_read(0, 20, 0, &result) && same(0, 20, 0));
    assert(burst.level == DISC_BURST_LEVELS && burst.fallback_sectors == 20);
    disc_fault = DISC_FAULT_NONE;
    disc_burst_init(&burst, &bus, disc, 0x12);

    /* Clock modes. A slow SCK: the fastest rate that works needs one, the slow ones do not, and one has none. */
    static uint32_t word_before[1 + 512];
    static const uint8_t slow_line[] = {1, 0xe, 0xd, 0xd, 1, 8, 0, 0, 0, 0, 0, 0};
    for (unsigned pass = 0; pass < 2; ++pass) {
        wired = !pass;
        word_before[0] = 0x12345678;
        assert(!disc_burst_tune(&burst, 3, word_before + 1) && word_before[0] == 0x12345678);
        for (unsigned level = 0; level < DISC_BURST_LEVELS; ++level)
            assert(burst.clock[level] == (wired ? slow_line[level] : 0));
        assert(burst.level == wired);
        for (uint8_t format = 0; format < 4; ++format)
            for (uint16_t piece = 256; piece <= 4096; piece *= 2) {
                burst.piece = piece;
                assert(!burst_read(2, 30, format, &result) && same(2, 30, format));
            }
        /* beside a DMA only modes that take pauses (burst_arm checks it), and then the fast one again */
        burst.piece = 256;
        dma_active = true;
        assert(!burst_read(1, 9, 0, &result) && same(1, 9, 0) && burst.level <= 2);
        dma_active = false;
        /* plugged in or pulled out after tuning */
        wired = !wired;
        assert(!burst_read(0, 36, 0, &result) && same(0, 36, 0) && !burst.fallback_sectors);
        printf("tuned %s a wired controller, then %s: level %u, %u bad checksums, %u link errors\n", pass ? "without" : "with",
               pass ? "with" : "without", burst.level, burst.bad_checksum, burst.bad_link);
        disc_burst_init(&burst, &bus, disc, 0x12);
    }
    wired = false;
    /* modes that do not exist */
    for (int clock = 1; clock < 12; ++clock)
        if (clock != DISC_CLOCK_SLOW) {
            disc_clock = clock;
            assert(burst_read(0, 1, 0, &result) == DISC_BURST_DEVICE && result == MMCE_FS_RESULT_INVALID);
        }
    disc_clock = -1;
    disc_burst_init(&burst, &bus, disc, 0x12);

    /* two readers in turn for different things, on a slow card: both get on */
    sd_posix_delay_us = 700;
    unsigned served[2] = {0, 0};
    for (unsigned turn = 0; turn < 40; ++turn) {
        const uint8_t bytes[] = {0x81, 0x28, 0x18, 0xa5, disc, 0, 0, 0, 5, 0, 1, turn & 1 ? 3 : 0, 1, 0, 0, 0};
        uint8_t reply = 0;
        link_select(0);
        for (unsigned i = 0; i < sizeof bytes; ++i) assert(!link_xfer(bytes[i], &reply, 1));
        served[turn & 1] += reply == 1;
        link_deselect();
    }
    sd_posix_delay_us = 0;
    printf("two readers in turn: %u and %u of 20 requests served\n", served[0], served[1]);
    assert(served[0] > 5 && served[1] > 5);

    /* the normal commands in between: files, views, READ_AT sessions, READ_SECTORS, blobs in the shared scratch */
    static uint8_t cue[256], cue2[256];
    uint32_t cue_bytes;
    assert(!mmce_fs_read_at(&bus, 0, file, 0, cue, sizeof cue, &cue_bytes, &result) && cue_bytes > 100 && cue_bytes < 256);
    for (uint32_t lba = 0; lba < 36; ++lba) {
        assert(!burst_read(lba, 2, 0, &result) && same(lba, 2, 0));
        assert(!mmce_fs_read_at(&bus, 0, file, lba, cue2, sizeof cue2, &got, &result));
        assert(got == cue_bytes - lba && !memcmp(cue2, cue + lba, got));
        assert(!mmce_fs_read_at(&bus, 0, view, lba * RAW, (uint8_t *)buffer, RAW, &got, &result) && got == RAW && same(lba, 1, 2));
        assert(!mmce_fs_read_sectors(&bus, 0, disc, lba, 2, MMCE_FS_SECTOR_RAW, (uint8_t *)buffer, &got, &result));
        assert(got == 2 * RAW && same(lba, 2, 2));
        uint8_t blob;
        assert(!mmce_fs_open_disc_blob(&bus, 0, disc, "NONE", MMCE_FS_BLOB_READ, &blob, &result) &&
               result == MMCE_FS_RESULT_NOT_FOUND);
    }
    assert(!burst.bad_checksum && !burst.bad_link);
    /* SET_DISC_OVERLAY through the library: sector 6 gets new user data, sector 7 is guarded */
    static uint8_t map[4096];
    static const uint8_t fixed[] = {'O', 'V', 'L', '1', 2, 0, 0, 0, 0, 8, 0, 0, 0, 0, 0, 0,
                                    6, 0, 0, 0, 1, 0, 0, 0, 7, 0, 0, 5, 1, 0, 0xff, 0xff};
    memcpy(map, fixed, sizeof fixed);
    uint32_t crc = ps1_mmce_fs_disc_crc32(0, map, sizeof fixed), out;
    for (unsigned i = 0; i < 4; ++i) map[12 + i] = (uint8_t)(crc >> (8 * i));
    for (unsigned i = 0; i < 2048; ++i) map[2048 + i] = (uint8_t)(i * 3 + 7);
    uint8_t blob;
    assert(!mmce_fs_open_disc_blob(&bus, 0, disc, "OVLT", MMCE_FS_BLOB_REPLACE, &blob, &result) && !result);
    for (unsigned at = 0; at < sizeof map; at += 2048)
        assert(!mmce_fs_write_file(&bus, 0, blob, map + at, 2048, &out, &result) && !result && out == 2048);
    assert(!mmce_fs_close_file(&bus, 0, blob, &result) && !result);
    assert(!mmce_fs_read_at(&bus, 0, view, 6 * RAW, (uint8_t *)buffer, RAW, &got, &result) && same(6, 1, 2));
    assert(!mmce_fs_set_disc_overlay(&bus, 0, disc, "OVLT", 1u << 5, &result) && !result);
    for (unsigned k = 0; k < 3; ++k) {
        assert(!burst_read(5, 2, 0, &result) && !memcmp((uint8_t *)buffer + 2048, map + 2048, 2048) && same(5, 1, 0));
        assert(burst_read(7, 1, 0, &result) == DISC_BURST_DEVICE && result == MMCE_FS_RESULT_ACCESS);
        assert(!burst_read(MMCE_FS_DISC_OVERLAY_WINDOW + 6, 1, 0, &result) && !memcmp(buffer, map + 2048, 2048));
        assert(!mmce_fs_read_at(&bus, 0, view, 6 * RAW, (uint8_t *)buffer, RAW, &got, &result) && got == RAW &&
               !memcmp((uint8_t *)buffer + 24, map + 2048, 2048));
        assert(!mmce_fs_read_at(&bus, 0, view, 7 * RAW - 100, (uint8_t *)buffer, 300, &got, &result) && got == 100 && result);
        assert(!mmce_fs_read_at(&bus, 0, view, 7 * RAW, (uint8_t *)buffer, 300, &got, &result) && got == 0 && result);
        assert(!mmce_fs_read_at(&bus, 0, view, (MMCE_FS_DISC_OVERLAY_WINDOW + 7) * RAW, (uint8_t *)buffer, RAW, &got, &result) &&
               got == RAW && !result && same(7, 1, 2));
    }
    static const char none[4];
    assert(!mmce_fs_set_disc_overlay(&bus, 0, disc, none, 0, &result) && !result);
    assert(!burst_read(5, 3, 0, &result) && same(5, 3, 0));
    assert(!mmce_fs_read_at(&bus, 0, view, 6 * RAW, (uint8_t *)buffer, RAW, &got, &result) && got == RAW && same(6, 1, 2));

    /* remounting never serves frames of the old mount */
    assert(!mmce_fs_close_disc(&bus, 0, disc, &result) && !result);
    assert(burst_read(0, 1, 0, &result) == DISC_BURST_DEVICE && result == MMCE_FS_RESULT_BAD_HANDLE);
    assert(!mmce_fs_open_disc(&bus, 0, "g.mmcd", &disc, &result) && !result);
    disc_burst_init(&burst, &bus, disc, 0x12);
    assert(!burst_read(1, 2, 0, &result) && same(1, 2, 0));
    /* CHANGE_DISC: the same handle and view, other sectors; bursts of the old disc are not served */
    assert(!mmce_fs_change_disc(&bus, 0, disc, 2, &result) && result == MMCE_FS_RESULT_RANGE);
    assert(!mmce_fs_close_disc(&bus, 0, disc, &result) && !result);
    assert(!mmce_fs_open_disc(&bus, 0, "both.m3u", &disc, &result) && !result);
    disc_burst_init(&burst, &bus, disc, 0x12);
    assert(!mmce_fs_open_disc_blob(&bus, 0, disc, "SECT", MMCE_FS_BLOB_READ, &view, &result) && !result);
    for (unsigned k = 0; k < 6; ++k) {
        const uint32_t add = k & 1 ? 0x99 : 0;
        assert(!burst_read(1, 2, 2, &result));
        for (unsigned i = 0; i < 2 * RAW; ++i) assert(((uint8_t *)buffer)[i] == (uint8_t)((1 + i / RAW) * 7 + i % RAW + add));
        assert(!mmce_fs_read_at(&bus, 0, view, 3 * RAW, (uint8_t *)buffer, RAW, &got, &result) && got == RAW);
        for (unsigned i = 0; i < RAW; ++i) assert(((uint8_t *)buffer)[i] == (uint8_t)(3 * 7 + i + add));
        assert(!mmce_fs_change_disc(&bus, 0, disc, MMCE_FS_DISC_NEXT, &result) && !result);
    }
    assert(!mmce_fs_close_disc(&bus, 0, disc, &result) && !result);
    assert(!mmce_fs_open_disc(&bus, 0, "g.mmcd", &disc, &result) && !result);
    disc_burst_init(&burst, &bus, disc, 0x12);
    /* Zeros at the end of a sector are told, not sent, if the client takes that: the same data, with fewer pieces. */
    assert(!mmce_fs_close_disc(&bus, 0, disc, &result) && !result);
    assert(!mmce_fs_open_disc(&bus, 0, "z.mmcd", &disc, &result) && !result);
    for (unsigned pass = 0; pass < 2 + DISC_FAULTS; ++pass) {
        static const uint16_t sizes[] = {2048, 2340, 2352, 2328}, start[] = {24, 12, 0, 24}, cuts[] = {256, 412, 2048};
        disc_burst_init(&burst, &bus, disc, 0x12);
        burst.zeros = pass > 0;
        disc_fault = pass < 2 ? 0 : pass - 2;
        disc_fault_every = 6;
        for (unsigned p = 0; p < 3; ++p)
            for (uint8_t format = 0; format < 4; ++format)
                for (uint16_t count = 1; count < 10; count += 4)
                    for (uint32_t lba = 0; lba + count <= 60; lba += count) {
                        burst.piece = cuts[p];
                        assert(!burst_read(lba, count, format, &result));
                        for (uint32_t i = 0; i < count * (uint32_t)sizes[format]; ++i) {
                            const uint32_t s = lba + i / sizes[format], at = i % sizes[format] + start[format], used = 24 + s * 173 % 2049;
                            assert(((uint8_t *)buffer)[i] == ((at >= used && at < 2072) || (at >= 2072 && s % 3 == 0) ? 0 : (uint8_t)((s * 7 + at) | 1)));
                        }
                    }
        printf("zeros %u, fault %u: %u pieces, %u answers for the rest\n", burst.zeros, disc_fault, burst.pieces, burst.zero_answers);
        static uint32_t all;
        if (!pass) { assert(!burst.zero_answers); all = burst.pieces; }
        if (pass == 1) assert(burst.zero_answers > 500 && burst.pieces < all * 7 / 10);
    }
    disc_fault = DISC_FAULT_NONE;
    assert(!mmce_fs_close_disc(&bus, 0, disc, &result) && !result);
    assert(!mmce_fs_open_disc(&bus, 0, "g.mmcd", &disc, &result) && !result);
    disc_burst_init(&burst, &bus, disc, 0x12);
    /* a backend without bursts does not know the command; everything else still works */
    backend.burst_arm = 0;
    assert(burst_read(0, 1, 0, &result) == DISC_BURST_UNSUPPORTED);
    assert(!mmce_fs_read_sectors(&bus, 0, disc, 3, 1, MMCE_FS_SECTOR_RAW, (uint8_t *)buffer, &got, &result) && same(3, 1, 2));

    stop = true;
    ps1_mc_exit_request = true;
    pthread_mutex_lock(&lock);
    pthread_cond_broadcast(&changed);
    pthread_mutex_unlock(&lock);
    pthread_join(t0, 0);
    pthread_join(t1, 0);
    printf("READ_SECTORS_BURST client and firmware agree (%u bursts, PSRAM %d)\n", bursts_seen, WITH_PSRAM);
    return 0;
}
