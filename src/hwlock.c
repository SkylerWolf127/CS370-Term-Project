#define _GNU_SOURCE  /* F_OFD_SETLK / F_OFD_SETLKW */

#include "hwlock.h"

#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <unistd.h>

int hwlock_open(const char *path, int *fd_out)
{
    int fd = open(path, O_RDWR | O_CREAT | O_CLOEXEC, 0644);
    if (fd < 0)
        return -1;
    *fd_out = fd;
    return 0;
}

void hwlock_close(int *fd)
{
    if (*fd >= 0)
        close(*fd);  /* drops any OFD lock still held through it */
    *fd = -1;
}

static int set(int fd, enum hw_device dev, short type, int cmd)
{
    struct flock fl;
    memset(&fl, 0, sizeof fl);  /* OFD locks require l_pid == 0 */
    fl.l_type = type;
    fl.l_whence = SEEK_SET;
    fl.l_start = (off_t)dev;
    fl.l_len = 1;
    return fcntl(fd, cmd, &fl);
}

int hwlock_acquire(int fd, enum hw_device dev, const volatile sig_atomic_t *abort_flag)
{
    for (;;) {
        if (set(fd, dev, F_WRLCK, F_OFD_SETLKW) == 0)
            return 0;
        if (errno != EINTR)
            return -1;
        if (abort_flag && *abort_flag) {
            errno = EINTR;
            return -1;
        }
    }
}

int hwlock_try(int fd, enum hw_device dev)
{
    if (set(fd, dev, F_WRLCK, F_OFD_SETLK) == 0)
        return 0;
    return errno == EAGAIN || errno == EACCES ? 1 : -1;
}

void hwlock_release(int fd, enum hw_device dev)
{
    set(fd, dev, F_UNLCK, F_OFD_SETLK);
}
