#include "ps1_mmce_fs_disc.h"

#include <fcntl.h>
#include <stdio.h>
#include <string.h>

#include "pico.h"
#include "sd.h"

#define DISC_MAX_TRACKS  99U
#define DISC_MAX_FILES   99U
#define DISC_NAME_POOL   3072U
#define DISC_PATH_MAX    256U
#define DISC_LINE_MAX    320U
#define DISC_FD_CACHE    2U /* descriptors for the two most recently read files */

typedef struct {
    uint32_t lba;       /* disc LBA of the file's first sector (excl. synthetic pregaps) */
    uint32_t sectors;   /* sectors stored in the file */
    uint16_t sector_size;
    uint16_t name;      /* offset into name pool */
} disc_file_t;

typedef struct {
    uint32_t first;     /* first LBA belonging to the track (INDEX 00 / pregap) */
    uint32_t index1;    /* INDEX 01 LBA */
    uint32_t index1_frame; /* INDEX 01 position within its file, in sectors */
    uint32_t synthetic; /* PREGAP sectors immediately before index1, not in a file */
    uint8_t type;       /* 0 audio, 1 mode1, 2 mode2 */
    uint8_t file;
} disc_track_t;

typedef struct {
    int fd;
    uint8_t file;
    uint32_t stamp;
} disc_fd_t;

static struct {
    bool mounted;
    uint8_t track_count;
    uint8_t file_count;
    uint32_t leadout;
    char directory[DISC_PATH_MAX];
    disc_file_t files[DISC_MAX_FILES];
    disc_track_t tracks[DISC_MAX_TRACKS];
    char names[DISC_NAME_POOL];
    uint16_t names_used;
} disc;

static disc_fd_t disc_fds[DISC_FD_CACHE];
static uint32_t disc_stamp;

/* Active sector stream (Core 0). */
static struct {
    uint32_t lba, count;
    uint8_t format;
    uint16_t size;
    int32_t loaded;            /* stream-relative sector index in sector_buffer, -1 none */
    uint16_t slice_start;
    uint8_t sector_buffer[2352];
} stream;

uint16_t ps1_mmce_fs_disc_format_size(uint8_t format) {
    switch (format) {
        case PS1_MMCE_FS_DISC_FORMAT_DATA: return 2048U;
        case PS1_MMCE_FS_DISC_FORMAT_RAW_NOSYNC: return 2340U;
        case PS1_MMCE_FS_DISC_FORMAT_RAW: return 2352U;
        case PS1_MMCE_FS_DISC_FORMAT_FORM2: return 2328U;
        default: return 0U;
    }
}

bool ps1_mmce_fs_disc_mounted(void) {
    return disc.mounted;
}

static void disc_close_fds(void) {
    for (unsigned i = 0U; i < DISC_FD_CACHE; ++i) {
        if (disc_fds[i].fd >= 0) {
            sd_close(disc_fds[i].fd);
        }
        disc_fds[i].fd = -1;
        disc_fds[i].stamp = 0U;
    }
}

void ps1_mmce_fs_disc_unmount(void) {
    disc_close_fds();
    memset(&disc, 0, sizeof(disc));
    stream.loaded = -1;
}

/* ---- CUE parsing ---- */

static bool disc_join(char* out, size_t capacity, const char* name) {
    int length = snprintf(out, capacity, "%s/%s", disc.directory, name);
    return length >= 0 && (size_t)length < capacity;
}

static const char* disc_skip_space(const char* p) {
    while (*p == ' ' || *p == '\t') {
        ++p;
    }
    return p;
}

static bool disc_keyword(const char** p, const char* word) {
    size_t n = strlen(word);
    for (size_t i = 0U; i < n; ++i) {
        char c = (*p)[i];
        if (c >= 'a' && c <= 'z') {
            c = (char)(c - 32);
        }
        if (c != word[i]) {
            return false;
        }
    }
    char end = (*p)[n];
    if (end != '\0' && end != ' ' && end != '\t') {
        return false;
    }
    *p = disc_skip_space(*p + n);
    return true;
}

static bool disc_msf(const char* p, uint32_t* frames) {
    unsigned m = 0U, s = 0U, f = 0U;
    int consumed = 0;
    if (sscanf(p, "%u:%u:%u%n", &m, &s, &f, &consumed) != 3 || s >= 60U || f >= 75U) {
        return false;
    }
    *frames = (m * 60U + s) * 75U + f;
    return true;
}

typedef struct {
    int fd;
    char chunk[128];
    int length, position;
    bool eof;
} disc_reader_t;

/* Reads one line (without CR/LF). Returns false at end of file. */
static bool disc_read_line(disc_reader_t* r, char* line, size_t capacity, bool* too_long) {
    size_t used = 0U;
    bool any = false;
    *too_long = false;
    for (;;) {
        if (r->position >= r->length) {
            if (r->eof) {
                break;
            }
            r->length = sd_read(r->fd, r->chunk, sizeof(r->chunk));
            r->position = 0;
            if (r->length <= 0) {
                r->eof = true;
                r->length = 0;
                break;
            }
        }
        char c = r->chunk[r->position++];
        any = true;
        if (c == '\n') {
            break;
        }
        if (c == '\r') {
            continue;
        }
        if (used + 1U < capacity) {
            line[used++] = c;
        } else {
            *too_long = true;
        }
    }
    line[used] = '\0';
    return any;
}

static ps1_mmce_fs_result_t disc_add_file(const char* p) {
    char name[DISC_PATH_MAX];
    size_t n = 0U;
    if (*p == '"') {
        ++p;
        while (*p && *p != '"' && n + 1U < sizeof(name)) {
            name[n++] = *p++;
        }
        if (*p != '"') {
            return PS1_MMCE_FS_RESULT_INVALID;
        }
        ++p;
    } else {
        while (*p && *p != ' ' && *p != '\t' && n + 1U < sizeof(name)) {
            name[n++] = *p++;
        }
    }
    name[n] = '\0';
    p = disc_skip_space(p);
    if (!n || !disc_keyword(&p, "BINARY")) {
        return PS1_MMCE_FS_RESULT_UNSUPPORTED; /* WAVE, MP3, MOTOROLA ... */
    }
    for (size_t i = 0U; i < n; ++i) {
        if (name[i] == '\\') {
            name[i] = '/';
        }
    }
    if (name[0] == '/' || strstr(name, "..") != NULL) {
        return PS1_MMCE_FS_RESULT_INVALID;
    }
    if (disc.file_count >= DISC_MAX_FILES || disc.names_used + n + 1U > DISC_NAME_POOL) {
        return PS1_MMCE_FS_RESULT_RANGE;
    }
    disc_file_t* f = &disc.files[disc.file_count++];
    memset(f, 0, sizeof(*f));
    f->name = disc.names_used;
    memcpy(&disc.names[disc.names_used], name, n + 1U);
    disc.names_used = (uint16_t)(disc.names_used + n + 1U);
    return PS1_MMCE_FS_RESULT_OK;
}

/* Track positions are first collected relative to their file; absolute LBAs
   are assigned once every file's size is known. */
typedef struct {
    uint32_t index0;    /* frames within file, valid if has_index0 */
    uint32_t index1;
    uint32_t pregap;
    bool has_index0, has_index1;
} disc_track_raw_t;

static disc_track_raw_t disc_raw[DISC_MAX_TRACKS];

static ps1_mmce_fs_result_t disc_parse(int fd) {
    disc_reader_t reader = {.fd = fd};
    char line[DISC_LINE_MAX];
    bool too_long = false;
    int current = -1;
    memset(disc_raw, 0, sizeof(disc_raw));
    while (disc_read_line(&reader, line, sizeof(line), &too_long)) {
        if (too_long) {
            return PS1_MMCE_FS_RESULT_INVALID;
        }
        const char* p = disc_skip_space(line);
        ps1_mmce_fs_result_t result = PS1_MMCE_FS_RESULT_OK;
        if (*p == '\0' || disc_keyword(&p, "REM") || disc_keyword(&p, "CATALOG") || disc_keyword(&p, "TITLE") ||
            disc_keyword(&p, "PERFORMER") || disc_keyword(&p, "SONGWRITER") || disc_keyword(&p, "FLAGS") ||
            disc_keyword(&p, "ISRC") || disc_keyword(&p, "CDTEXTFILE")) {
            continue;
        } else if (disc_keyword(&p, "FILE")) {
            result = disc_add_file(p);
        } else if (disc_keyword(&p, "TRACK")) {
            unsigned number = 0U;
            int consumed = 0;
            if (!disc.file_count || sscanf(p, "%u%n", &number, &consumed) != 1 ||
                number != disc.track_count + 1U || number > DISC_MAX_TRACKS) {
                return PS1_MMCE_FS_RESULT_INVALID;
            }
            p = disc_skip_space(p + consumed);
            disc_track_t* t = &disc.tracks[disc.track_count];
            uint16_t size;
            if (disc_keyword(&p, "MODE1/2048")) {
                t->type = 1U; size = 2048U;
            } else if (disc_keyword(&p, "MODE1/2352")) {
                t->type = 1U; size = 2352U;
            } else if (disc_keyword(&p, "MODE2/2352")) {
                t->type = 2U; size = 2352U;
            } else if (disc_keyword(&p, "AUDIO")) {
                t->type = 0U; size = 2352U;
            } else {
                return PS1_MMCE_FS_RESULT_UNSUPPORTED; /* MODE2/2336, CDG, ... */
            }
            disc_file_t* f = &disc.files[disc.file_count - 1U];
            if (f->sector_size && f->sector_size != size) {
                return PS1_MMCE_FS_RESULT_INVALID; /* mixed sector sizes in one file */
            }
            f->sector_size = size;
            t->file = (uint8_t)(disc.file_count - 1U);
            current = disc.track_count++;
        } else if (disc_keyword(&p, "INDEX")) {
            unsigned index = 0U;
            int consumed = 0;
            uint32_t frames = 0U;
            if (current < 0 || sscanf(p, "%u%n", &index, &consumed) != 1 ||
                !disc_msf(disc_skip_space(p + consumed), &frames)) {
                return PS1_MMCE_FS_RESULT_INVALID;
            }
            if (index == 0U) {
                disc_raw[current].index0 = frames;
                disc_raw[current].has_index0 = true;
            } else if (index == 1U) {
                disc_raw[current].index1 = frames;
                disc_raw[current].has_index1 = true;
            } /* higher indices: ignored */
        } else if (disc_keyword(&p, "PREGAP")) {
            uint32_t frames = 0U;
            if (current < 0 || disc_raw[current].has_index1 || !disc_msf(p, &frames)) {
                return PS1_MMCE_FS_RESULT_INVALID;
            }
            disc_raw[current].pregap = frames;
        } else {
            return PS1_MMCE_FS_RESULT_UNSUPPORTED; /* POSTGAP and unknown directives */
        }
        if (result != PS1_MMCE_FS_RESULT_OK) {
            return result;
        }
    }
    return disc.track_count ? PS1_MMCE_FS_RESULT_OK : PS1_MMCE_FS_RESULT_INVALID;
}

static ps1_mmce_fs_result_t disc_layout(void) {
    char path[DISC_PATH_MAX];
    uint32_t running = 0U;
    unsigned t = 0U;
    for (unsigned f = 0U; f < disc.file_count; ++f) {
        disc_file_t* file = &disc.files[f];
        if (!file->sector_size || !disc_join(path, sizeof(path), &disc.names[file->name])) {
            return PS1_MMCE_FS_RESULT_INVALID;
        }
        int fd = sd_open(path, O_RDONLY);
        if (fd < 0) {
            return PS1_MMCE_FS_RESULT_NOT_FOUND;
        }
        uint64_t bytes = sd_filesize64(fd);
        sd_close(fd);
        if (!bytes || bytes % file->sector_size || bytes / file->sector_size > 0x00FFFFFFU) {
            return PS1_MMCE_FS_RESULT_INVALID;
        }
        file->sectors = (uint32_t)(bytes / file->sector_size);
        uint32_t synthetic = 0U;
        file->lba = running;
        for (; t < disc.track_count && disc.tracks[t].file == f; ++t) {
            disc_track_raw_t* raw = &disc_raw[t];
            disc_track_t* track = &disc.tracks[t];
            if (!raw->has_index1 || raw->index1 >= file->sectors ||
                (raw->has_index0 && raw->index0 > raw->index1)) {
                return PS1_MMCE_FS_RESULT_INVALID;
            }
            synthetic += raw->pregap;
            track->synthetic = raw->pregap;
            track->index1_frame = raw->index1;
            track->index1 = running + synthetic + raw->index1;
            track->first = track->index1 - raw->pregap -
                           (raw->has_index0 ? raw->index1 - raw->index0 : 0U);
            if (t > 0U && track->first < disc.tracks[t - 1U].index1) {
                return PS1_MMCE_FS_RESULT_INVALID; /* overlapping / out of order */
            }
        }
        running += file->sectors + synthetic;
    }
    if (t != disc.track_count) {
        return PS1_MMCE_FS_RESULT_INVALID;
    }
    disc.leadout = running;
    return PS1_MMCE_FS_RESULT_OK;
}

ps1_mmce_fs_result_t ps1_mmce_fs_disc_mount(const char* physical_cue) {
    if (disc.mounted) {
        return PS1_MMCE_FS_RESULT_NO_HANDLES;
    }
    ps1_mmce_fs_disc_unmount();
    const char* slash = strrchr(physical_cue, '/');
    size_t dir_length = slash ? (size_t)(slash - physical_cue) : 0U;
    if (dir_length >= sizeof(disc.directory)) {
        return PS1_MMCE_FS_RESULT_NAME_TOO_LONG;
    }
    memcpy(disc.directory, physical_cue, dir_length);
    disc.directory[dir_length] = '\0';
    int fd = sd_open(physical_cue, O_RDONLY);
    if (fd < 0) {
        ps1_mmce_fs_disc_unmount();
        return PS1_MMCE_FS_RESULT_NOT_FOUND;
    }
    ps1_mmce_fs_result_t result = disc_parse(fd);
    sd_close(fd);
    if (result == PS1_MMCE_FS_RESULT_OK) {
        result = disc_layout();
    }
    if (result != PS1_MMCE_FS_RESULT_OK) {
        ps1_mmce_fs_disc_unmount();
    } else {
        disc.mounted = true;
    }
    return result;
}

/* ---- sector production ---- */

static int disc_fd(uint8_t file) {
    unsigned victim = 0U;
    for (unsigned i = 0U; i < DISC_FD_CACHE; ++i) {
        if (disc_fds[i].fd >= 0 && disc_fds[i].file == file) {
            disc_fds[i].stamp = ++disc_stamp;
            return disc_fds[i].fd;
        }
        if (disc_fds[i].fd < 0 || disc_fds[i].stamp < disc_fds[victim].stamp) {
            victim = i;
        }
    }
    char path[DISC_PATH_MAX];
    if (!disc_join(path, sizeof(path), &disc.names[disc.files[file].name])) {
        return -1;
    }
    if (disc_fds[victim].fd >= 0) {
        sd_close(disc_fds[victim].fd);
    }
    disc_fds[victim].fd = sd_open(path, O_RDONLY);
    disc_fds[victim].file = file;
    disc_fds[victim].stamp = ++disc_stamp;
    return disc_fds[victim].fd;
}

static const disc_track_t* disc_track_at(uint32_t lba) {
    const disc_track_t* found = NULL;
    for (unsigned t = 0U; t < disc.track_count; ++t) {
        if (disc.tracks[t].first <= lba) {
            found = &disc.tracks[t];
        }
    }
    return found;
}

/* Loads one sector and selects the requested slice. */
static ps1_mmce_fs_result_t disc_load(uint32_t lba) {
    const disc_track_t* track = disc_track_at(lba);
    if (lba >= disc.leadout || track == NULL) {
        return PS1_MMCE_FS_RESULT_RANGE;
    }
    const disc_file_t* file = &disc.files[track->file];
    uint16_t start = 0U;
    if (file->sector_size == 2048U) {
        if (stream.format != PS1_MMCE_FS_DISC_FORMAT_DATA) {
            return PS1_MMCE_FS_RESULT_UNSUPPORTED;
        }
    } else if (track->type == 0U) {
        if (stream.format != PS1_MMCE_FS_DISC_FORMAT_RAW) {
            return PS1_MMCE_FS_RESULT_INVALID;
        }
    } else {
        switch (stream.format) {
            case PS1_MMCE_FS_DISC_FORMAT_DATA: start = track->type == 1U ? 16U : 24U; break;
            case PS1_MMCE_FS_DISC_FORMAT_RAW_NOSYNC: start = 12U; break;
            case PS1_MMCE_FS_DISC_FORMAT_FORM2: start = 24U; break;
            default: start = 0U; break;
        }
    }
    stream.slice_start = start;
    if (lba >= track->index1 - track->synthetic && lba < track->index1) {
        memset(stream.sector_buffer, 0, sizeof(stream.sector_buffer)); /* PREGAP: not in any file */
        return PS1_MMCE_FS_RESULT_OK;
    }
    uint32_t frame = lba >= track->index1 ? track->index1_frame + (lba - track->index1)
                                          : track->index1_frame - (track->index1 - track->synthetic - lba);
    if (frame >= file->sectors) {
        return PS1_MMCE_FS_RESULT_RANGE;
    }
    int fd = disc_fd(track->file);
    if (fd < 0 || sd_seek64(fd, (int64_t)frame * file->sector_size, SEEK_SET) != 0 ||
        sd_read(fd, stream.sector_buffer, file->sector_size) != (int)file->sector_size) {
        return PS1_MMCE_FS_RESULT_IO_ERROR;
    }
    return PS1_MMCE_FS_RESULT_OK;
}

ps1_mmce_fs_result_t ps1_mmce_fs_disc_begin(uint32_t lba, uint32_t count, uint8_t format) {
    stream.size = ps1_mmce_fs_disc_format_size(format);
    stream.lba = lba;
    stream.count = count;
    stream.format = format;
    stream.loaded = -1;
    if (!disc.mounted) {
        return PS1_MMCE_FS_RESULT_BAD_HANDLE;
    }
    if (!stream.size || !count) {
        return PS1_MMCE_FS_RESULT_INVALID;
    }
    if (lba >= disc.leadout) {
        return PS1_MMCE_FS_RESULT_RANGE;
    }
    return PS1_MMCE_FS_RESULT_OK;
}

uint16_t ps1_mmce_fs_disc_fill(uint8_t* block, uint16_t capacity, uint32_t stream_offset, ps1_mmce_fs_result_t* result) {
    uint16_t filled = 0U;
    uint32_t total = stream.count * stream.size;
    *result = PS1_MMCE_FS_RESULT_OK;
    while (filled < capacity && stream_offset < total) {
        int32_t sector = (int32_t)(stream_offset / stream.size);
        uint16_t within = (uint16_t)(stream_offset % stream.size);
        if (sector != stream.loaded) {
            *result = disc_load(stream.lba + (uint32_t)sector);
            if (*result != PS1_MMCE_FS_RESULT_OK) {
                stream.loaded = -1;
                break;
            }
            stream.loaded = sector;
        }
        uint32_t n = (uint32_t)stream.size - within;
        if (n > (uint32_t)(capacity - filled)) {
            n = (uint32_t)(capacity - filled);
        }
        memcpy(block + filled, stream.sector_buffer + stream.slice_start + within, n);
        filled = (uint16_t)(filled + n);
        stream_offset += n;
    }
    return filled;
}

/* ---- TOC (Core 1) ---- */

ps1_mmce_fs_result_t __time_critical_func(ps1_mmce_fs_disc_toc)(uint8_t track, uint8_t* a, uint8_t* b, uint32_t* lba) {
    *a = 0U;
    *b = 0U;
    *lba = 0U;
    if (!disc.mounted) {
        return PS1_MMCE_FS_RESULT_BAD_HANDLE;
    }
    if (track == 0U) {
        *a = 1U;
        *b = disc.track_count;
        *lba = disc.leadout;
        return PS1_MMCE_FS_RESULT_OK;
    }
    if (track > disc.track_count) {
        return PS1_MMCE_FS_RESULT_RANGE;
    }
    *a = disc.tracks[track - 1U].type;
    *lba = disc.tracks[track - 1U].index1;
    return PS1_MMCE_FS_RESULT_OK;
}

void ps1_mmce_fs_disc_init(void) {
    for (unsigned i = 0U; i < DISC_FD_CACHE; ++i) {
        disc_fds[i].fd = -1;
    }
    memset(&disc, 0, sizeof(disc));
    stream.loaded = -1;
}
