/* sd.h over POSIX files below MMCE_TEST_ROOT (MMCE image test). */
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "sd.h"

#define FILES 16
static int host[FILES] = {-1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1};
int sd_test_open_files;

static void full(const char *path, char *out, size_t size) {
    snprintf(out, size, "%s%s", getenv("MMCE_TEST_ROOT"), path);
}
int sd_open(const char *path, int oflag) {
    char p[1024];
    full(path, p, sizeof p);
    for (int fd = 0; fd < FILES; ++fd)
        if (host[fd] < 0) {
            host[fd] = open(p, oflag, 0644);
            if (host[fd] < 0) return -1;
            ++sd_test_open_files;
            return fd;
        }
    return -1;
}
int sd_close(int fd) {
    if (fd < 0 || fd >= FILES || host[fd] < 0) return -1;
    int r = close(host[fd]);
    host[fd] = -1;
    --sd_test_open_files;
    return r;
}
void sd_flush(int fd) { if (fd >= 0 && fd < FILES && host[fd] >= 0) fsync(host[fd]); }
volatile unsigned sd_posix_delay_us;   /* a slow card */
int sd_read(int fd, void *buf, size_t count) {
    if (sd_posix_delay_us) usleep(sd_posix_delay_us);
    if (fd < 0 || fd >= FILES || host[fd] < 0) return -1;
    size_t got = 0;
    while (got < count) {
        ssize_t n = read(host[fd], (char *)buf + got, count - got);
        if (n < 0) return -1;
        if (!n) break;
        got += (size_t)n;
    }
    return (int)got;
}
int sd_write_once(int fd, const void *buf, uint32_t count, uint32_t *written) {
    *written = 0;
    if (fd < 0 || fd >= FILES || host[fd] < 0) return -1;
    ssize_t n = write(host[fd], buf, count);
    if (n < 0) return -1;
    *written = (uint32_t)n;
    return 0;
}
int sd_exists(const char *path) {
    char p[1024];
    struct stat st;
    full(path, p, sizeof p);
    return stat(p, &st) == 0;
}
bool sd_is_dir(int fd) {
    struct stat st;
    return fd >= 0 && fd < FILES && host[fd] >= 0 && fstat(host[fd], &st) == 0 && S_ISDIR(st.st_mode);
}
uint64_t sd_filesize64(int fd) {
    struct stat st;
    return fd >= 0 && fd < FILES && host[fd] >= 0 && fstat(host[fd], &st) == 0 ? (uint64_t)st.st_size : 0U;
}
/* As SdFat: a file position past the end of the file is refused. */
int sd_seek64(int fd, int64_t offset, int whence) {
    if (fd < 0 || fd >= FILES || host[fd] < 0 || whence != SEEK_SET || offset < 0 ||
        (uint64_t)offset > sd_filesize64(fd))
        return -1;
    return lseek(host[fd], offset, SEEK_SET) < 0 ? -1 : 0;
}
uint64_t sd_tell64(int fd) { return (uint64_t)lseek(host[fd], 0, SEEK_CUR); }
/* Unused by the code under test. */
int sd_remove(const char *path) { (void)path; return -1; }
int sd_rmdir(const char *path) { (void)path; return -1; }
int sd_mkdir(const char *path) { (void)path; return -1; }
int sd_rename(const char *a, const char *b) { (void)a; (void)b; return -1; }
int sd_iterate_dir_checked(int dir, int *entry) { (void)dir; (void)entry; return -1; }
size_t sd_get_name(int fd, char *name, size_t size) { (void)fd; (void)name; (void)size; return 0; }
