#define _POSIX_C_SOURCE 200809L

#include "durable.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#define DURABLE_PATH_MAX 512

static durable_write_fn g_write = write;

void durable_set_write(durable_write_fn fn)
{
    g_write = fn ? fn : write;
}

int durable_fsync_dir(const char *dir)
{
    int fd = open(dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0)
        return -1;
    int rc = fsync(fd);
    int e = errno;
    close(fd);
    errno = e;
    return rc == 0 ? 0 : -1;
}

int durable_fsync_parent(const char *path)
{
    const char *slash = strrchr(path, '/');
    if (!slash)
        return durable_fsync_dir(".");
    char dir[DURABLE_PATH_MAX];
    size_t n = (size_t)(slash - path);
    if (n == 0)
        return durable_fsync_dir("/");
    if (n >= sizeof dir) {
        errno = ENAMETOOLONG;
        return -1;
    }
    memcpy(dir, path, n);
    dir[n] = '\0';
    return durable_fsync_dir(dir);
}

int durable_replace(const char *path, const char *data, size_t len)
{
    char tmp[DURABLE_PATH_MAX];
    if (snprintf(tmp, sizeof tmp, "%s.tmp", path) >= (int)sizeof tmp) {
        errno = ENAMETOOLONG;
        return -1;
    }
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0)
        return -1;

    int ok = 1;
    size_t done = 0;
    while (ok && done < len) {
        ssize_t n = g_write(fd, data + done, len - done);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0) {
            if (n == 0)
                errno = EIO;
            ok = 0;
        } else {
            done += (size_t)n;
        }
    }
    int e = errno;
    if (ok && fsync(fd) != 0) {
        e = errno;
        ok = 0;
    }
    if (close(fd) != 0 && ok) {
        e = errno;
        ok = 0;
    }
    if (ok && rename(tmp, path) != 0) {
        e = errno;
        ok = 0;
    }
    if (!ok) {
        unlink(tmp);  /* the real file was never touched */
        errno = e;
        return -1;
    }
    /* The new contents are in place; this makes the rename survive power loss. */
    return durable_fsync_parent(path);
}
