#include "ps1_mmce_fs_playlist.h"

#include <fcntl.h>
#include <string.h>
#include <strings.h>

#include "sd.h"

bool ps1_mmce_fs_is_playlist(const char* path) {
    size_t length = strlen(path);
    return length > 4U && strcasecmp(path + length - 4U, ".m3u") == 0;
}

ps1_mmce_fs_result_t ps1_mmce_fs_playlist_entry(const char* list, unsigned number, char* out, size_t size) {
    static const char utf8_mark[] = "\xEF\xBB\xBF";
    const char* slash = strrchr(list, '/');
    const size_t directory = slash == NULL ? 0U : (size_t)(slash - list) + 1U;
    size_t length = 0U; /* of the entry in out; 0: at the beginning of a line */
    bool skip = false, begin = true, end = false;
    char part[64];
    if (directory >= size) {
        return PS1_MMCE_FS_RESULT_NAME_TOO_LONG;
    }
    int fd = sd_open(list, O_RDONLY);
    if (fd < 0) {
        return PS1_MMCE_FS_RESULT_NOT_FOUND;
    }
    ps1_mmce_fs_result_t result = PS1_MMCE_FS_RESULT_RANGE;
    while (number != 0U && !end) {
        int got = sd_read(fd, part, sizeof(part));
        if (got < 0) {
            result = PS1_MMCE_FS_RESULT_IO_ERROR;
            break;
        }
        end = got < (int)sizeof(part);
        int i = begin && got >= 3 && memcmp(part, utf8_mark, 3) == 0 ? 3 : 0;
        begin = false;
        for (; i <= got && number != 0U; ++i) {
            if (i == got && !end) {
                break; /* the line goes on in the next part */
            }
            char c = i == got ? '\n' : part[i];
            if (c == '\r' || c == '\n') {
                while (length != 0U && (out[length - 1U] == ' ' || out[length - 1U] == '\t')) {
                    --length;
                }
                if (length != 0U && --number == 0U) {
                    out[length] = '\0';
                    result = length + 1U < size ? PS1_MMCE_FS_RESULT_OK : PS1_MMCE_FS_RESULT_NAME_TOO_LONG;
                }
                length = 0U;
                skip = false;
            } else if (skip || (length == 0U && (c == ' ' || c == '\t'))) {
                continue;
            } else if (length == 0U && c == '#') {
                skip = true;
            } else {
                if (length == 0U && c != '/' && c != '\\') {
                    memcpy(out, list, directory);
                    length = directory;
                }
                if (length + 1U < size) {
                    out[length++] = c == '\\' ? '/' : c;
                }
            }
        }
    }
    sd_close(fd);
    return result;
}
