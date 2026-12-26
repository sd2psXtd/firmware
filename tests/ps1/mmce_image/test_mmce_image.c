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
#include "ps1_mmce_fs_playlist.h"

static uint8_t zeros;   /* of a burst frame */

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

/* ---- SET_DISC_OVERLAY ---- */
static int set_overlay(uint8_t disc, const char *tag, uint32_t guard) {
    reset();
    op->handle = disc;
    memcpy(op->path[0], tag, 4);
    op->length = guard;
    return run(PS1_MMCE_FS_OP_SET_OVERLAY);
}
static void le(uint8_t *p, uint32_t v, unsigned n) {
    while (n--) { *p++ = (uint8_t)v; v >>= 8; }
}
typedef struct { uint32_t lba, group, count, data; } test_run_t;
static uint8_t overlay_blob[512 + 5 * 2048];
/* Blob OVLT: these runs, five data sectors at 512 (sector k: bytes k * 31 + i). */
static void put_overlay(uint8_t disc, const test_run_t *runs, uint32_t count, uint32_t bytes) {
    uint8_t view;
    memset(overlay_blob, 0, 512);
    memcpy(overlay_blob, "OVL1", 4);
    le(overlay_blob + 4, count, 4);
    le(overlay_blob + 8, 512, 4);
    for (uint32_t k = 0; k < (count > 62 ? 1 : count); ++k) {
        le(overlay_blob + 16 + 8 * k, runs[k].lba | runs[k].group << 24, 4);
        le(overlay_blob + 20 + 8 * k, runs[k].count, 2);
        le(overlay_blob + 22 + 8 * k, runs[k].data, 2);
    }
    for (uint32_t i = 0; i < 5 * 2048; ++i) overlay_blob[512 + i] = (uint8_t)(i / 2048 * 31 + i % 2048 * 5 + 1);
    if (count <= 62) le(overlay_blob + 12, ps1_mmce_fs_disc_crc32(0, overlay_blob, 16 + 8 * count), 4);
    assert(open_blob(disc, "OVLT", 1, &view) == 0);
    for (uint32_t at = 0; at < bytes; at += 4096)
        assert(write_bytes(view, overlay_blob + at, bytes - at < 4096 ? bytes - at : 4096) == 0);
    assert(close_op(PS1_MMCE_FS_OP_CLOSE_FILE, view) == 0);
}
/* What a read of the sector data must return; -1: guarded. */
static int overlay_byte(uint32_t lba, uint32_t i, const test_run_t *runs, uint32_t count, uint32_t guard, int window) {
    for (uint32_t k = 0; k < count; ++k) {
        if (lba < runs[k].lba || lba >= runs[k].lba + runs[k].count) continue;
        if (!window && (guard >> runs[k].group & 1)) return -1;
        if (runs[k].data != 0xffff && i >= 24 && i < 24 + 2048)
            return overlay_blob[512 + (runs[k].data + lba - runs[k].lba) * 2048 + i - 24];
    }
    return pattern(lba, i);
}
static void check_overlay(uint8_t d) {
    static const test_run_t runs[] = {{3, 0, 2, 1}, {5, 1, 1, 0xffff}, {6, 1, 1, 0}, {9, 31, 2, 3}, {39, 2, 1, 4}};
    static const uint16_t start[] = {24, 12, 0, 24}, sizes[] = {2048, 2340, 2352, 2328};
    static uint8_t buf[4096], frame_copy[2352];
    const uint32_t n = sizeof runs / sizeof runs[0];
    int r;
    uint8_t v;
    uint64_t pos;
    assert(open_blob(d, "SECT", 0, &v) == 0);
    int files = sd_test_open_files;
    put_overlay(d, runs, n, sizeof overlay_blob);
    assert(set_overlay(d, "NONE", 0) == PS1_MMCE_FS_RESULT_NOT_FOUND);
    assert(set_overlay(4, "OVLT", 0) == PS1_MMCE_FS_RESULT_BAD_HANDLE);
    assert(set_overlay(v, "OVLT", 0) == PS1_MMCE_FS_RESULT_BAD_HANDLE);
    assert(sd_test_open_files == files);
    static const uint32_t guards[] = {0, 2, 0x80000004u, 0xffffffffu};
    for (unsigned g = 0; g < 4; ++g) {
        uint32_t guard = guards[g];
        assert(set_overlay(d, "OVLT", guard) == 0 && sd_test_open_files == files + 1);
        for (int window = 0; window < 2; ++window)
            for (uint32_t lba = 0; lba < 40; ++lba) {
                uint32_t at = lba + (window ? 0x80000u : 0);
                int guarded = overlay_byte(lba, 0, runs, n, guard, window) < 0;
                for (uint8_t f = 0; f < 4; ++f) {
                    uint32_t got = read_stream(PS1_MMCE_FS_OP_READ_SECTORS, d, at, sizes[f], f, buf, &r);
                    assert(guarded ? r == PS1_MMCE_FS_RESULT_ACCESS && got == 0 : r == 0 && got == sizes[f]);
                    for (uint32_t i = 0; i < got; ++i) assert(buf[i] == overlay_byte(lba, start[f] + i, runs, n, guard, window));
                    /* the same as a burst */
                    ps1_mmce_fs_disc_burst_request(d, at, f, 2352);
                    while (ps1_mmce_fs_disc_burst_task()) { }
                    const uint8_t *frame = NULL;
                    ps1_mmce_fs_result_t br;
                    ps1_mmce_fs_disc_burst_state_t state = ps1_mmce_fs_disc_burst_frame(at, &frame, &zeros, &br);
                    assert(guarded ? state == PS1_MMCE_FS_DISC_BURST_ERROR && br == PS1_MMCE_FS_RESULT_ACCESS
                                   : state == PS1_MMCE_FS_DISC_BURST_READY);
                    if (!guarded) assert(!memcmp(frame, buf, sizes[f]));
                }
                /* SECT, crossing into the next sector: what comes before a guarded one is delivered */
                uint32_t offset = at * 2352u + 2300u, want = 600;
                assert(seek(v, offset, 0, &pos) == 0 && pos == offset);
                uint32_t got = read_stream(PS1_MMCE_FS_OP_READ, v, 0, want, 0, buf, &r), i = 0;
                for (; i < want; ++i) {
                    uint32_t s = lba + (2300 + i) / 2352;
                    int b = s < 40 ? overlay_byte(s, (2300 + i) % 2352, runs, n, guard, window) : -2;
                    if (b == -2) { i = want; break; }
                    if (b < 0) break;
                    assert(i < got && buf[i] == b);
                }
                assert(got == i && (r == 0) == (got == want));
                assert(seek(v, 0, 1, &pos) == 0 && pos == offset + got);
            }
        /* a stream delivers the sectors before a guarded one */
        if (g == 1) {
            uint32_t got = read_stream(PS1_MMCE_FS_OP_READ_SECTORS, d, 4, 2 * 2048, 0, buf, &r);
            assert(got == 2048 && r == PS1_MMCE_FS_RESULT_ACCESS && buf[0] == overlay_byte(4, 24, runs, n, guard, 0));
        }
    }
    /* audio and the lead-out are as before, in the window too */
    assert(read_stream(PS1_MMCE_FS_OP_READ_SECTORS, d, 0x80000 + 45, 2352, 2, buf, &r) == 2352 && buf[0] == pattern(5, 0x40));
    assert(read_stream(PS1_MMCE_FS_OP_READ_SECTORS, d, 0x80000 + 50, 2352, 2, buf, &r) == 0 && r == PS1_MMCE_FS_RESULT_RANGE);
    /* a burst frame loaded with the overlay is not served without it */
    ps1_mmce_fs_disc_burst_request(d, 3, 2, 2352);
    while (ps1_mmce_fs_disc_burst_task()) { }
    assert(set_overlay(d, "\0\0\0\0", 0) == 0 && sd_test_open_files == files);
    const uint8_t *frame;
    ps1_mmce_fs_result_t br;
    assert(ps1_mmce_fs_disc_burst_frame(3, &frame, &zeros, &br) == PS1_MMCE_FS_DISC_BURST_LOADING);
    while (ps1_mmce_fs_disc_burst_task()) { }
    assert(ps1_mmce_fs_disc_burst_frame(3, &frame, &zeros, &br) == PS1_MMCE_FS_DISC_BURST_READY);
    memcpy(frame_copy, frame, 2352);
    for (uint32_t i = 0; i < 2352; ++i) assert(frame_copy[i] == pattern(3, i));
    assert(read_stream(PS1_MMCE_FS_OP_READ_SECTORS, d, 0x80000, 2352, 2, buf, &r) == 0 && r == PS1_MMCE_FS_RESULT_RANGE);
    /* refused blobs leave no overlay behind */
    static const struct { test_run_t run[2]; uint32_t count; } bad[] = {
        {{{3, 0, 0, 0}}, 1}, {{{5, 0, 2, 0}, {6, 0, 1, 0}}, 2}, {{{7, 0, 1, 0}, {6, 0, 1, 0}}, 2}, {{{49, 0, 2, 0}}, 1},
        {{{50, 0, 1, 0xffff}}, 1}, {{{0, 32, 1, 0}}, 1}, {{{0, 0, 1, 5}}, 1}, {{{0, 0, 2, 4}}, 1}, {{{0, 0, 1, 0}}, 257},
        {{{0, 0, 1, 0}}, 0x20000002u}};
    for (unsigned k = 0; k < sizeof bad / sizeof bad[0]; ++k) {
        assert(set_overlay(d, "NAME", 0) == PS1_MMCE_FS_RESULT_INVALID);
        put_overlay(d, bad[k].run, bad[k].count, sizeof overlay_blob);
        assert(set_overlay(d, "OVLT", 0) == PS1_MMCE_FS_RESULT_INVALID && sd_test_open_files == files);
        assert(ps1_mmce_fs_disc_window() == 0);
    }
    put_overlay(d, runs, n, sizeof overlay_blob);
    assert(open_blob(d, "OVLT", 2, &v) == 0 && seek(v, 17, 0, &pos) == 0 && write_bytes(v, overlay_blob, 1) == 0);
    assert(close_op(PS1_MMCE_FS_OP_CLOSE_FILE, v) == 0);
    assert(set_overlay(d, "OVLT", 0) == PS1_MMCE_FS_RESULT_INVALID);   /* CRC */
    put_overlay(d, runs, 0, 512);
    assert(set_overlay(d, "OVLT", 0) == 0 && ps1_mmce_fs_disc_window() == 0);   /* empty */
    /* the overlay ends with the mount */
    put_overlay(d, runs, n, sizeof overlay_blob);
    assert(set_overlay(d, "OVLT", 0) == 0 && ps1_mmce_fs_disc_window() == 0x80000u * 2352u);
    assert(close_op(PS1_MMCE_FS_OP_CLOSE_DISC, d) == 0 && sd_test_open_files == 0 && ps1_mmce_fs_disc_window() == 0);
}

/* ---- playlists and CHANGE_DISC ---- */
static int change_disc(uint8_t disc, uint8_t number) {
    reset();
    op->handle = disc;
    op->flags = number;
    return run(PS1_MMCE_FS_OP_CHANGE_DISC);
}
/* The disc of a: 50 sectors, of b: 30 ones with other bytes; through the
   sector commands and an open SECT view, with the overlay or not. */
static void check_disc(uint8_t d, uint8_t sect, int second, int with_overlay) {
    static uint8_t buf[4096];
    uint8_t a, b;
    uint32_t lba;
    int r;
    const uint32_t tag = second ? 0x99 : 0;
    assert(ps1_mmce_fs_disc_toc(0, &a, &b, &lba) == 0 && lba == (second ? 30u : 50u) && b == (second ? 1 : 2));
    assert((ps1_mmce_fs_disc_window() != 0) == with_overlay);
    uint64_t pos;
    for (uint32_t s = 9; s < 12; ++s) {
        assert(read_stream(PS1_MMCE_FS_OP_READ_SECTORS, d, s, 2352, 2, buf, &r) == 2352 && r == 0);
        for (uint32_t i = 0; i < 2352; ++i)
            assert(buf[i] == (with_overlay && s == 10 && i >= 24 && i < 2072 ? overlay_blob[512 + i - 24] : pattern(s, tag + i)));
        assert(seek(sect, s * 2352u, 0, &pos) == 0 && pos == s * 2352u);
        assert(read_stream(PS1_MMCE_FS_OP_READ, sect, 0, 2352, 0, buf, &r) == 2352 && r == 0);
        for (uint32_t i = 0; i < 2352; ++i)
            assert(buf[i] == (with_overlay && s == 10 && i >= 24 && i < 2072 ? overlay_blob[512 + i - 24] : pattern(s, tag + i)));
    }
    assert(read_stream(PS1_MMCE_FS_OP_READ_SECTORS, d, lba, 2352, 2, buf, &r) == 0 && r == PS1_MMCE_FS_RESULT_RANGE);
}
static void check_playlist(void) {
    static const char second[] = "Disc 2 of the game with a rather long name, longer than one part that is read.mmcd";
    static const test_run_t run1[] = {{10, 3, 1, 0}, {20, 7, 2, 1}};
    char out[256], full[256];
    uint8_t d, sect, blob, w, buf[256];
    uint64_t pos;
    int r;
    assert(ps1_mmce_fs_is_playlist("/a.M3u") && !ps1_mmce_fs_is_playlist("/a.m3u8") && !ps1_mmce_fs_is_playlist("m3u"));
    assert(ps1_mmce_fs_playlist_entry("/set/both.m3u", 1, out, sizeof out) == 0 && !strcmp(out, "/g.mmcd"));
    snprintf(full, sizeof full, "/set/%s", second);
    assert(ps1_mmce_fs_playlist_entry("/set/both.m3u", 2, out, sizeof out) == 0 && !strcmp(out, full));
    assert(ps1_mmce_fs_playlist_entry("/hole.m3u", 3, out, sizeof out) == 0 && !strcmp(out, full));
    assert(ps1_mmce_fs_playlist_entry("/hole.m3u", 3, out, strlen(full)) == PS1_MMCE_FS_RESULT_NAME_TOO_LONG);
    assert(ps1_mmce_fs_playlist_entry("/hole.m3u", 4, out, sizeof out) == PS1_MMCE_FS_RESULT_RANGE);
    assert(ps1_mmce_fs_playlist_entry("/none.m3u", 1, out, sizeof out) == PS1_MMCE_FS_RESULT_RANGE);
    assert(ps1_mmce_fs_playlist_entry("/gone.m3u", 1, out, sizeof out) == PS1_MMCE_FS_RESULT_NOT_FOUND);
    assert(ps1_mmce_fs_playlist_entry("/long.m3u", 1, out, sizeof out) == PS1_MMCE_FS_RESULT_NAME_TOO_LONG);
    assert(ps1_mmce_fs_playlist_entry("/long.m3u", 2, out, sizeof out) == 0 && !strcmp(out, "/\xef\xbc\xa6.mmcd"));

    assert(open_disc("gone.m3u", &d) == PS1_MMCE_FS_RESULT_NOT_FOUND);
    assert(open_disc("none.m3u", &d) == PS1_MMCE_FS_RESULT_INVALID && sd_test_open_files == 0);
    /* what a client does: every disc's overlay, then the first disc again */
    assert(open_disc("set/both.m3u", &d) == 0);
    assert(change_disc((uint8_t)(d + 1), 0) == PS1_MMCE_FS_RESULT_BAD_HANDLE);
    assert(open_blob(d, "SECT", 0, &sect) == 0 && open_blob(d, "XNEW", 0, &blob) == PS1_MMCE_FS_RESULT_NOT_FOUND);
    put_overlay(d, run1, 2, sizeof overlay_blob);
    assert(open_blob(d, "OVLT", 0, &blob) == 0 && set_overlay(d, "OVLT", 1u << 7) == 0);
    int files = sd_test_open_files;   /* disc, overlay, two views */
    assert(files == 4);
    check_disc(d, sect, 0, 1);
    assert(change_disc(d, 2) == 0 && sd_test_open_files == files - 1);
    check_disc(d, sect, 1, 0);
    assert(read_stream(PS1_MMCE_FS_OP_READ, blob, 0, 256, 0, buf, &r) == 0 && r == PS1_MMCE_FS_RESULT_EOF);   /* no such blob here */
    assert(change_disc(d, 1) == 0 && sd_test_open_files == files);
    check_disc(d, sect, 0, 1);
    assert(read_stream(PS1_MMCE_FS_OP_READ, blob, 0, 256, 0, buf, &r) == 256 && !memcmp(buf, overlay_blob, 256));
    assert(read_stream(PS1_MMCE_FS_OP_READ_SECTORS, d, 20, 2048, 0, buf, &r) == 0 && r == PS1_MMCE_FS_RESULT_ACCESS);   /* its guard */
    /* the next one, after the last one the first; a number that is not there */
    for (int k = 1; k < 5; ++k) { assert(change_disc(d, 0) == 0); check_disc(d, sect, k & 1, !(k & 1)); }
    assert(change_disc(d, 3) == PS1_MMCE_FS_RESULT_RANGE && change_disc(d, 200) == PS1_MMCE_FS_RESULT_RANGE);
    check_disc(d, sect, 0, 1);
    /* the ring of READ_AT and the burst frames of the old disc are gone */
    reset(); op->handle = sect; op->offset = 9 * 2352;
    assert(run(PS1_MMCE_FS_OP_READ_AT) == 0);
    for (int k = 0; k < 40; ++k) ps1_mmce_fs_run();
    ps1_mmce_fs_disc_burst_request(d, 9, 0, 512);
    for (int k = 0; k < 10; ++k) ps1_mmce_fs_run();
    const uint8_t *frame;
    ps1_mmce_fs_result_t result;
    assert(ps1_mmce_fs_get_ra()->end > 9 * 2352 && ps1_mmce_fs_disc_burst_frame(9, &frame, &zeros, &result) == PS1_MMCE_FS_DISC_BURST_READY);
    assert(change_disc(d, 0) == 0 && ps1_mmce_fs_get_ra()->handle == 0);
    assert(ps1_mmce_fs_disc_burst_frame(9, &frame, &zeros, &result) == PS1_MMCE_FS_DISC_BURST_LOADING);
    check_disc(d, sect, 1, 0);
    /* nothing is thrown away under a blob being written */
    assert(open_blob(d, "XAPI", 1, &w) == 0 && change_disc(d, 0) == PS1_MMCE_FS_RESULT_ACCESS);
    check_disc(d, sect, 1, 0);
    assert(close_op(PS1_MMCE_FS_OP_CLOSE_FILE, w) == 0 && change_disc(d, 0) == 0);
    /* a lost overlay blob: not without it */
    assert(change_disc(d, 0) == 0);
    put_overlay(d, run1, 2, sizeof overlay_blob);
    assert(set_overlay(d, "OVLT", 0) == 0 && change_disc(d, 0) == 0);
    check_disc(d, sect, 0, 1);
    memset(buf, 0xee, 16);
    assert(change_disc(d, 0) == 0 && open_blob(d, "OVLT", 2, &w) == 0 && write_bytes(w, buf, 16) == 0 && close_op(PS1_MMCE_FS_OP_CLOSE_FILE, w) == 0);
    assert(change_disc(d, 0) == 0 && change_disc(d, 0) == PS1_MMCE_FS_RESULT_INVALID);
    check_disc(d, sect, 0, 1);
    assert(seek(blob, 0, 0, &pos) == 0 && close_op(PS1_MMCE_FS_OP_CLOSE_DISC, d) == 0 && sd_test_open_files == 0);
    /* an image that is missing: the old one stays, with its views and overlay */
    assert(open_disc("hole.m3u", &d) == 0 && open_blob(d, "SECT", 0, &sect) == 0 && set_overlay(d, "OVLT", 0) == 0);
    for (int k = 0; k < 2; ++k) {
        assert(change_disc(d, 0) == PS1_MMCE_FS_RESULT_NOT_FOUND && sd_test_open_files == 3);
        check_disc(d, sect, 0, 1);
    }
    assert(change_disc(d, 3) == 0 && ps1_mmce_fs_disc_window() == 0);   /* a new handle: none set on this one */
    check_disc(d, sect, 1, 0);
    assert(close_op(PS1_MMCE_FS_OP_CLOSE_DISC, d) == 0 && sd_test_open_files == 0);
    /* an image is a list of one */
    assert(open_disc("g.mmcd", &d) == 0 && open_blob(d, "SECT", 0, &sect) == 0 && ps1_mmce_fs_disc_window() == 0);
    assert(change_disc(d, 0) == 0 && change_disc(d, 1) == 0 && change_disc(d, 2) == PS1_MMCE_FS_RESULT_RANGE);
    check_disc(d, sect, 0, 0);
    assert(close_op(PS1_MMCE_FS_OP_CLOSE_DISC, d) == 0 && sd_test_open_files == 0);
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
    assert(open_disc("g.mmcd", &d) == 0);
    check_overlay(d);
    check_playlist();
    check_switch_cleanup();
    puts("mmce image tests passed");
#if WITH_PSRAM
    for (unsigned i = 0; i < 128; ++i) assert(cache[i] == 0x5a);
    for (unsigned i = 0; i < sizeof(bigmem.ps2.dirty_map); ++i) assert(bigmem.ps2.dirty_map[i] == 0xa5);
#endif
    return 0;
}
