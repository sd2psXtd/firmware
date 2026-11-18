#include "ps1_mmce_fs_cue.h"

#include <fcntl.h>
#include <stdio.h>
#include <string.h>

#include "sd.h"

#define CUE_LINE_MAX 320U

bool ps1_mmce_fs_cue_bin_path(const disc_layout_t* disc, unsigned file, char path[DISC_PATH_MAX]) {
    int length = snprintf(path, DISC_PATH_MAX, "%s/%s", disc->directory, &disc->names[disc->files[file].name]);
    return length >= 0 && (size_t)length < DISC_PATH_MAX;
}

static const char* cue_skip_space(const char* p) {
    while (*p == ' ' || *p == '\t') {
        ++p;
    }
    return p;
}

static bool cue_keyword(const char** p, const char* word) {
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
    *p = cue_skip_space(*p + n);
    return true;
}

static bool cue_msf(const char* p, uint32_t* frames) {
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
} cue_reader_t;

/* Reads one line (without CR/LF). Returns false at end of file. */
static bool cue_read_line(cue_reader_t* r, char* line, size_t capacity, bool* too_long) {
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

static ps1_mmce_fs_result_t cue_add_file(disc_layout_t* disc, uint16_t* names_used, const char* p) {
    bool quoted = *p == '"';
    if (quoted) {
        ++p;
    }
    const char* name = p;
    size_t n = 0U;
    if (quoted) {
        while (*p && *p != '"' && n + 1U < DISC_PATH_MAX) {
            ++p;
            ++n;
        }
        if (*p != '"') {
            return PS1_MMCE_FS_RESULT_INVALID;
        }
        ++p;
    } else {
        while (*p && *p != ' ' && *p != '\t' && n + 1U < DISC_PATH_MAX) {
            ++p;
            ++n;
        }
    }
    p = cue_skip_space(p);
    if (!n || !cue_keyword(&p, "BINARY")) {
        return PS1_MMCE_FS_RESULT_UNSUPPORTED; /* WAVE, MP3, MOTOROLA ... */
    }
    if (name[0] == '/' || name[0] == '\\') {
        return PS1_MMCE_FS_RESULT_INVALID;
    }
    for (size_t i = 1U; i < n; ++i) {
        if (name[i - 1U] == '.' && name[i] == '.') {
            return PS1_MMCE_FS_RESULT_INVALID;
        }
    }
    if (disc->file_count >= DISC_MAX_FILES || *names_used + n + 1U > DISC_NAME_POOL) {
        return PS1_MMCE_FS_RESULT_RANGE;
    }
    disc_file_t* f = &disc->files[disc->file_count++];
    f->name = *names_used;
    char* stored = &disc->names[f->name];
    for (size_t i = 0U; i < n; ++i) {
        stored[i] = name[i] == '\\' ? '/' : name[i];
    }
    stored[n] = '\0';
    *names_used = (uint16_t)(*names_used + n + 1U);
    return PS1_MMCE_FS_RESULT_OK;
}

static ps1_mmce_fs_result_t cue_parse(disc_layout_t* disc, int fd) {
    cue_reader_t reader = {.fd = fd};
    char line[CUE_LINE_MAX];
    bool too_long = false;
    int current = -1;
    uint16_t names_used = 0U;
    while (cue_read_line(&reader, line, sizeof(line), &too_long)) {
        if (too_long) {
            return PS1_MMCE_FS_RESULT_INVALID;
        }
        const char* p = cue_skip_space(line);
        ps1_mmce_fs_result_t result = PS1_MMCE_FS_RESULT_OK;
        if (*p == '\0' || cue_keyword(&p, "REM") || cue_keyword(&p, "CATALOG") || cue_keyword(&p, "TITLE") ||
            cue_keyword(&p, "PERFORMER") || cue_keyword(&p, "SONGWRITER") || cue_keyword(&p, "FLAGS") ||
            cue_keyword(&p, "ISRC") || cue_keyword(&p, "CDTEXTFILE")) {
            continue;
        } else if (cue_keyword(&p, "FILE")) {
            result = cue_add_file(disc, &names_used, p);
        } else if (cue_keyword(&p, "TRACK")) {
            unsigned number = 0U;
            int consumed = 0;
            if (!disc->file_count || sscanf(p, "%u%n", &number, &consumed) != 1 ||
                number != disc->track_count + 1U || number > DISC_MAX_TRACKS) {
                return PS1_MMCE_FS_RESULT_INVALID;
            }
            p = cue_skip_space(p + consumed);
            disc_track_t* t = &disc->tracks[disc->track_count];
            uint16_t size;
            if (cue_keyword(&p, "MODE1/2048")) {
                t->type = 1U; size = 2048U;
            } else if (cue_keyword(&p, "MODE1/2352")) {
                t->type = 1U; size = 2352U;
            } else if (cue_keyword(&p, "MODE2/2352")) {
                t->type = 2U; size = 2352U;
            } else if (cue_keyword(&p, "AUDIO")) {
                t->type = 0U; size = 2352U;
            } else {
                return PS1_MMCE_FS_RESULT_UNSUPPORTED; /* MODE2/2336, CDG, ... */
            }
            disc_file_t* f = &disc->files[disc->file_count - 1U];
            if (f->sector_size && f->sector_size != size) {
                return PS1_MMCE_FS_RESULT_INVALID; /* mixed sector sizes in one file */
            }
            f->sector_size = size;
            t->file = (uint8_t)(disc->file_count - 1U);
            current = disc->track_count++;
        } else if (cue_keyword(&p, "INDEX")) {
            unsigned index = 0U;
            int consumed = 0;
            uint32_t frames = 0U;
            if (current < 0 || sscanf(p, "%u%n", &index, &consumed) != 1 ||
                !cue_msf(cue_skip_space(p + consumed), &frames)) {
                return PS1_MMCE_FS_RESULT_INVALID;
            }
            if (index == 0U) {
                disc->tracks[current].cue.index0 = frames;
                disc->tracks[current].cue.has_index0 = true;
            } else if (index == 1U) {
                disc->tracks[current].cue.index1 = frames;
                disc->tracks[current].cue.has_index1 = true;
            } /* higher indices: ignored */
        } else if (cue_keyword(&p, "PREGAP")) {
            uint32_t frames = 0U;
            if (current < 0 || disc->tracks[current].cue.has_index1 || !cue_msf(p, &frames)) {
                return PS1_MMCE_FS_RESULT_INVALID;
            }
            disc->tracks[current].cue.pregap = frames;
        } else {
            return PS1_MMCE_FS_RESULT_UNSUPPORTED; /* POSTGAP and unknown directives */
        }
        if (result != PS1_MMCE_FS_RESULT_OK) {
            return result;
        }
    }
    return disc->track_count ? PS1_MMCE_FS_RESULT_OK : PS1_MMCE_FS_RESULT_INVALID;
}

static ps1_mmce_fs_result_t cue_layout(disc_layout_t* disc) {
    char path[DISC_PATH_MAX];
    uint32_t running = 0U;
    unsigned t = 0U;
    for (unsigned f = 0U; f < disc->file_count; ++f) {
        disc_file_t* file = &disc->files[f];
        if (!file->sector_size || !ps1_mmce_fs_cue_bin_path(disc, f, path)) {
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
        for (; t < disc->track_count && disc->tracks[t].file == f; ++t) {
            disc_track_t* track = &disc->tracks[t];
            cue_track_positions_t raw = track->cue;
            if (!raw.has_index1 || raw.index1 >= file->sectors ||
                (raw.has_index0 && raw.index0 > raw.index1)) {
                return PS1_MMCE_FS_RESULT_INVALID;
            }
            synthetic += raw.pregap;
            track->synthetic = raw.pregap;
            track->index1_frame = raw.index1;
            track->index1 = running + synthetic + raw.index1;
            track->first = track->index1 - raw.pregap -
                           (raw.has_index0 ? raw.index1 - raw.index0 : 0U);
            if (t > 0U && track->first < disc->tracks[t - 1U].index1) {
                return PS1_MMCE_FS_RESULT_INVALID; /* overlapping / out of order */
            }
        }
        running += file->sectors + synthetic;
    }
    if (t != disc->track_count) {
        return PS1_MMCE_FS_RESULT_INVALID;
    }
    disc->leadout = running;
    return PS1_MMCE_FS_RESULT_OK;
}

ps1_mmce_fs_result_t ps1_mmce_fs_cue_load(disc_layout_t* disc, const char* physical_cue) {
    const char* slash = strrchr(physical_cue, '/');
    size_t dir_length = slash ? (size_t)(slash - physical_cue) : 0U;
    if (dir_length >= sizeof(disc->directory)) {
        return PS1_MMCE_FS_RESULT_NAME_TOO_LONG;
    }
    memcpy(disc->directory, physical_cue, dir_length);
    disc->directory[dir_length] = '\0';
    int fd = sd_open(physical_cue, O_RDONLY);
    if (fd < 0) {
        return PS1_MMCE_FS_RESULT_NOT_FOUND;
    }
    ps1_mmce_fs_result_t result = cue_parse(disc, fd);
    sd_close(fd);
    if (result == PS1_MMCE_FS_RESULT_OK) {
        result = cue_layout(disc);
    }
    return result;
}
