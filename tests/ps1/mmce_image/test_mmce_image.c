/* Host test: PS1 MMCE FS single-file image mount and blob views
 * (ps1-mmce/doc/ps1-mmce-image.md) through the Core 0 operations of
 * ps1_mmce_fs.c / ps1_mmce_fs_disc.c, with sd.h over POSIX files.
 * Usage: MMCE_TEST_ROOT=<dir> test_mmce_image (dir holds g.mmcd, g.cue). */
#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "bigmem.h"
#if WITH_PSRAM
bigmem_t bigmem;
_Alignas(8) uint8_t cache[BIGMEM_CACHE_MIN_BYTES];
#endif
#include "ps1_mmce_fs.h"
#include "ps1_mmce_fs_disc.h"

extern int sd_test_open_files;
static ps1_mmce_fs_op_data_t *op;

static int run(int operation) {
    ps1_mmce_fs_signal_operation(operation);
    for (int i = 0; i < 100000 && !ps1_mmce_fs_idle(); ++i) ps1_mmce_fs_run();
    assert(ps1_mmce_fs_idle());
    return op->result;
}
static void reset(void) { memset(op, 0, sizeof *op); }
static int open_disc(const char *path, uint8_t *handle) {
    reset();
    strcpy(op->path[0], path);
    int r = run(PS1_MMCE_FS_OP_OPEN_DISC);
    *handle = op->handle;
    if (!r) ps1_mmce_fs_mark_handle_delivered(*handle);
    return r;
}
static int open_blob(uint8_t disc, const char *tag, uint8_t access, uint8_t *handle) {
    reset();
    op->handle = disc;
    op->flags = access;
    memcpy(op->path[0], tag, 4);
    int r = run(PS1_MMCE_FS_OP_OPEN_BLOB);
    *handle = op->handle;
    if (!r) ps1_mmce_fs_mark_handle_delivered(*handle);
    return r;
}
static int close_op(int operation, uint8_t handle) {
    reset();
    op->handle = handle;
    return run(operation);
}
static int seek(uint8_t handle, int64_t offset, uint8_t whence, uint64_t *position) {
    reset();
    op->handle = handle;
    op->offset = offset;
    op->whence = whence;
    int r = run(PS1_MMCE_FS_OP_SEEK_FILE);
    if (position) *position = op->position;
    return r;
}
static int write_bytes(uint8_t handle, const uint8_t *data, uint32_t length) {
    for (uint32_t at = 0; at < length; at += 256) {
        uint32_t n = length - at < 256 ? length - at : 256;
        reset();
        op->handle = handle;
        op->length = length;
        memcpy(op->buffer[0], data + at, n);
        op->buffer_length[0] = (uint16_t)n;
        int r = run(PS1_MMCE_FS_OP_WRITE);
        if (r) return r;
        assert(op->bytes_written == n);
    }
    return 0;
}
/* READ_FILE / READ_SECTORS stream of at most 16 blocks; returns the bytes. */
static uint32_t read_stream(int operation, uint8_t handle, int64_t offset, uint32_t length, uint8_t flags,
                            uint8_t *out, int *result) {
    reset();
    op->handle = handle;
    op->offset = offset;
    op->length = length;
    op->flags = flags;
    *result = run(operation);
    uint32_t got = 0;
    for (unsigned b = 0; b < PS1_MMCE_FS_BUFFER_COUNT; ++b) {
        if (op->buffer_state[b] == 0) break;   /* NOT_READY */
        memcpy(out + got, op->buffer[b], op->buffer_length[b]);
        got += op->buffer_length[b];
    }
    return got;
}
static uint8_t pattern(uint32_t sector, uint32_t i) { return (uint8_t)(sector * 7 + i); }

static void check_interrupted_read(uint8_t handle) {
    uint8_t before[16], after[16];
    int result;
    assert(seek(handle, 42, SEEK_SET, NULL) == PS1_MMCE_FS_RESULT_OK);
    assert(read_stream(PS1_MMCE_FS_OP_READ, handle, 0, sizeof(before), 0,
                       before, &result) == sizeof(before));
    assert(result == PS1_MMCE_FS_RESULT_OK);

    /* The worker completed, but the client lost the completion footer. */
    ps1_mmce_fs_abort();
    assert(!ps1_mmce_fs_is_ready());
    ps1_mmce_fs_run();
    assert(ps1_mmce_fs_is_ready());
    assert(seek(handle, 42, SEEK_SET, NULL) == PS1_MMCE_FS_RESULT_OK);
    assert(read_stream(PS1_MMCE_FS_OP_READ, handle, 0, sizeof(after), 0,
                       after, &result) == sizeof(after));
    assert(result == PS1_MMCE_FS_RESULT_OK && memcmp(before, after, sizeof(before)) == 0);
    ps1_mmce_fs_finish_read();
}

static void check_switch_cleanup(void) {
    uint8_t disc = 0;
    assert(open_disc("g.mmcd", &disc) == 0);
    reset();
    strcpy(op->path[0], "g.mmcd");
    assert(run(PS1_MMCE_FS_OP_OPEN_FILE) == PS1_MMCE_FS_RESULT_OK);
    uint8_t handle = op->handle;
    ps1_mmce_fs_mark_handle_delivered(handle);
    reset();
    op->handle = handle;
    op->length = (PS1_MMCE_FS_BUFFER_COUNT + 1) * PS1_MMCE_FS_BLOCK_SIZE;
    ps1_mmce_fs_signal_operation(PS1_MMCE_FS_OP_READ);
    ps1_mmce_fs_run();
    assert(op->bytes_read == PS1_MMCE_FS_BUFFER_COUNT * PS1_MMCE_FS_BLOCK_SIZE);
    assert(!ps1_mmce_fs_idle() && ps1_mmce_fs_can_switch_card());
    int open_files = sd_test_open_files;
    ps1_mmce_fs_abort(); /* Core 1 exits without another POLL. */
    /* A card switch keeps the client's file and disc; the read rewinds. */
    ps1_mmce_fs_card_switch();
    assert(ps1_mmce_fs_is_ready() && op->bytes_read == 0 && sd_test_open_files == open_files);
    uint64_t position = 1;
    assert(seek(handle, 0, SEEK_CUR, &position) == PS1_MMCE_FS_RESULT_OK && position == 0);
    uint8_t a, b;
    uint32_t lba;
    assert(ps1_mmce_fs_disc_toc(0, &a, &b, &lba) == 0 && a == 1 && b == 2 && lba == 50);
    /* CLOSE_ALL releases the file and the disc, e.g. those of a crashed client. */
    reset();
    assert(run(PS1_MMCE_FS_OP_CLOSE_ALL) == PS1_MMCE_FS_RESULT_OK && sd_test_open_files == 0);
    assert(seek(handle, 0, SEEK_CUR, &position) == PS1_MMCE_FS_RESULT_BAD_HANDLE);
    assert(ps1_mmce_fs_disc_toc(0, &a, &b, &lba) != 0);
    reset();
    assert(run(PS1_MMCE_FS_OP_CLOSE_ALL) == PS1_MMCE_FS_RESULT_OK);
    assert(open_disc("g.mmcd", &disc) == 0);
    /* Leaving PS1 mode closes everything. */
    ps1_mmce_fs_reset();
    assert(ps1_mmce_fs_is_ready() && sd_test_open_files == 0);

    strcpy(op->path[0], "accepted.bin");
    op->flags = 0x0A; /* read/write + create */
    assert(run(PS1_MMCE_FS_OP_OPEN_FILE) == PS1_MMCE_FS_RESULT_OK);
    handle = op->handle;
    ps1_mmce_fs_mark_handle_delivered(handle);
    const uint8_t payload[] = {7, 8, 9};
    reset();
    op->handle = handle;
    op->length = sizeof(payload);
    op->buffer_length[0] = sizeof(payload);
    memcpy(op->buffer[0], payload, sizeof(payload));
    ps1_mmce_fs_signal_operation(PS1_MMCE_FS_OP_WRITE);
    assert(!ps1_mmce_fs_can_switch_card());
    ps1_mmce_fs_abort(); /* Exit raced with publication of the write. */
    ps1_mmce_fs_reset();
    assert(ps1_mmce_fs_is_ready() && sd_test_open_files == 0);

    strcpy(op->path[0], "accepted.bin");
    assert(run(PS1_MMCE_FS_OP_OPEN_FILE) == PS1_MMCE_FS_RESULT_OK);
    handle = op->handle;
    ps1_mmce_fs_mark_handle_delivered(handle);
    uint8_t readback[sizeof(payload)];
    int result;
    assert(read_stream(PS1_MMCE_FS_OP_READ, handle, 0, sizeof(readback), 0,
                       readback, &result) == sizeof(readback));
    assert(result == PS1_MMCE_FS_RESULT_OK && memcmp(readback, payload, sizeof(payload)) == 0);
    assert(close_op(PS1_MMCE_FS_OP_CLOSE_FILE, handle) == 0 && sd_test_open_files == 0);
}

int main(void) {
    ps1_mmce_fs_init();
    op = ps1_mmce_fs_get_op_data();
#if WITH_PSRAM
    /* PS2 mode can overwrite the entire shared workspace between sessions. */
    ps1_mmce_fs_reset();
    memset(&bigmem, 0xa5, sizeof(bigmem));
    memset(cache, 0x5a, sizeof(cache));
    ps1_mmce_fs_init();
    assert(sd_test_open_files == 0);
#endif
    static uint8_t buf[8192], data[6000];
    uint8_t d = 0, v = 0, w = 0;
    int r;
    for (uint32_t i = 0; i < sizeof data; ++i) data[i] = (uint8_t)(i * 13 + 5);

    assert(open_disc("missing.mmcd", &d) == PS1_MMCE_FS_RESULT_NOT_FOUND);
    assert(open_disc("g.cue", &d) == PS1_MMCE_FS_RESULT_UNSUPPORTED);
    assert(open_disc("g.mmcd", &d) == 0 && d >= 1 && d <= 4);
    uint8_t a, b;
    uint32_t lba;
    assert(ps1_mmce_fs_disc_toc(0, &a, &b, &lba) == 0 && a == 1 && b == 2 && lba == 50);
    assert(ps1_mmce_fs_disc_toc(2, &a, &b, &lba) == 0 && a == 0 && lba == 42);
    uint8_t q[10], f;
    uint16_t count;
    assert(ps1_mmce_fs_disc_subq(0, &lba, q, &f, &count) == 0 && count == 2 && lba == 20 && q[5] == 0x23);
    assert(ps1_mmce_fs_disc_subq(2, &lba, q, &f, &count) == PS1_MMCE_FS_RESULT_RANGE && count == 2);
    /* GET_SUBQ_AT: binary search over the sorted table */
    assert(ps1_mmce_fs_disc_subq_at(20, q, &f, &count) == 0 && count == 2 && q[5] == 0x23);
    assert(ps1_mmce_fs_disc_subq_at(40, q, &f, &count) == 0 && q[5] == 0x43);
    for (uint32_t l = 0; l < 60; ++l)
        if (l != 20 && l != 40) assert(ps1_mmce_fs_disc_subq_at(l, q, &f, &count) == PS1_MMCE_FS_RESULT_NOT_FOUND && count == 2);

    /* READ_SECTORS DATA at LBA 16 (MODE2: user data at 24). */
    uint32_t got = read_stream(PS1_MMCE_FS_OP_READ_SECTORS, d, 16, 2048, 0, buf, &r);
    assert(r == 0 && got == 2048);
    for (uint32_t i = 0; i < 2048; ++i) assert(buf[i] == pattern(16, 24 + i));
    /* RAW in the audio track */
    got = read_stream(PS1_MMCE_FS_OP_READ_SECTORS, d, 45, 2352, 2, buf, &r);
    assert(r == 0 && got == 2352 && buf[0] == pattern(5, 0x40) && buf[2351] == pattern(5, 0x40 + 2351));

    /* SECT: raw bytes at byte offsets, read only. */
    assert(open_blob(d, "SECT", 1, &v) == PS1_MMCE_FS_RESULT_ACCESS);
    assert(open_blob(d, "SECT", 0, &v) == 0 && v == PS1_MMCE_FS_FIRST_VIEW);
    check_interrupted_read(v);
    uint64_t pos = 0;
    assert(seek(v, 2352 * 5 + 17, 0, &pos) == 0 && pos == 2352 * 5 + 17);
    got = read_stream(PS1_MMCE_FS_OP_READ, v, 0, 3000, 0, buf, &r);
    assert(r == 0 && got == 3000);
    for (uint32_t i = 0; i < 3000; ++i) assert(buf[i] == pattern((2352 * 5 + 17 + i) / 2352, (2352 * 5 + 17 + i) % 2352));
    assert(seek(v, 0, 2, &pos) == 0 && pos == 50u * 2352);
    assert(seek(v, -10, 2, &pos) == 0);
    got = read_stream(PS1_MMCE_FS_OP_READ, v, 0, 100, 0, buf, &r);
    assert(got == 10 && r == PS1_MMCE_FS_RESULT_EOF);
    assert(close_op(PS1_MMCE_FS_OP_CLOSE_FILE, v) == 0);

    /* replace: invisible until CLOSE_FILE; written out of order. */
    assert(open_blob(d, "XAPP", 0, &v) == PS1_MMCE_FS_RESULT_NOT_FOUND);
    assert(open_blob(d, "XAPP", 3, &v) == PS1_MMCE_FS_RESULT_INVALID);
    assert(open_blob(3, "XAPP", 0, &v) == PS1_MMCE_FS_RESULT_BAD_HANDLE);
    assert(open_blob(d, "XAPP", 1, &v) == 0);
    assert(open_blob(d, "XAPI", 1, &w) == PS1_MMCE_FS_RESULT_ACCESS);   /* one writing view */
    assert(seek(v, 4000, 0, &pos) == 0 && pos == 4000);
    assert(write_bytes(v, data + 4000, 2000) == 0);
    assert(seek(v, 0, 0, &pos) == 0);
    assert(write_bytes(v, data, 4000) == 0);
    assert(seek(v, 0, 2, &pos) == 0 && pos == 6000);
    assert(open_blob(d, "XAPP", 0, &w) == PS1_MMCE_FS_RESULT_NOT_FOUND);
    assert(close_op(PS1_MMCE_FS_OP_CLOSE_FILE, v) == 0);
    assert(open_blob(d, "XAPP", 0, &v) == 0);
    got = read_stream(PS1_MMCE_FS_OP_READ, v, 0, 4096, 0, buf, &r);
    assert(r == 0 && got == 4096 && !memcmp(buf, data, 4096));
    got = read_stream(PS1_MMCE_FS_OP_READ, v, 0, 4096, 0, buf, &r);
    assert(got == 1904 && r == PS1_MMCE_FS_RESULT_EOF && !memcmp(buf, data + 4096, 1904));
    uint32_t r_write = write_bytes(v, data, 4);
    assert(r_write == PS1_MMCE_FS_RESULT_ACCESS);   /* read view */

    /* update in place: fixed size; the read view sees it. */
    assert(open_blob(d, "XAPP", 2, &w) == 0);
    assert(seek(w, 5000, 0, &pos) == 0);
    assert(write_bytes(w, data, 1000) == 0);
    assert(write_bytes(w, data, 1) != 0);   /* past the end */
    assert(close_op(PS1_MMCE_FS_OP_CLOSE_FILE, w) == 0);
    assert(seek(v, 5000, 0, &pos) == 0);
    got = read_stream(PS1_MMCE_FS_OP_READ, v, 0, 1000, 0, buf, &r);
    assert(got == 1000 && !memcmp(buf, data, 1000));

    /* four views at most; views use no public handle slot. */
    uint8_t extra[3];
    for (int k = 0; k < 3; ++k) assert(open_blob(d, "NAME", 0, &extra[k]) == 0);
    assert(open_blob(d, "NAME", 0, &w) == PS1_MMCE_FS_RESULT_NO_HANDLES);
    for (int k = 0; k < 3; ++k) assert(close_op(PS1_MMCE_FS_OP_CLOSE_FILE, extra[k]) == 0);
    /* a disc handle is not a file: BAD_HANDLE for file ops */
    assert(seek(d, 0, 0, &pos) == PS1_MMCE_FS_RESULT_BAD_HANDLE);

    /* CLOSE_DISC ends the views; an uncommitted replace is discarded. */
    assert(open_blob(d, "XAPI", 1, &w) == 0);
    assert(write_bytes(w, data, 100) == 0);
    assert(close_op(PS1_MMCE_FS_OP_CLOSE_DISC, d) == 0);
    assert(seek(v, 0, 0, &pos) == PS1_MMCE_FS_RESULT_BAD_HANDLE);
    assert(sd_test_open_files == 0);
    assert(open_disc("g.mmcd", &d) == 0);
    assert(open_blob(d, "XAPI", 0, &w) == PS1_MMCE_FS_RESULT_NOT_FOUND);
    assert(close_op(PS1_MMCE_FS_OP_CLOSE_DISC, d) == 0);
    assert(sd_test_open_files == 0);
    check_switch_cleanup();
    puts("mmce image tests passed");
#if WITH_PSRAM
    for (unsigned i = 0; i < 128; ++i) assert(cache[i] == 0x5a);
    for (unsigned i = 0; i < sizeof(bigmem.ps2.dirty_map); ++i) assert(bigmem.ps2.dirty_map[i] == 0xa5);
#endif
    return 0;
}
