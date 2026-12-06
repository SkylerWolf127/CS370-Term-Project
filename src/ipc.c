#define _GNU_SOURCE  /* SOCK_CLOEXEC, SOCK_NONBLOCK */

#include "ipc.h"

#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "camera.h"
#include "light.h"
#include "soil.h"
#include "soil_i2c.h"

void ipc_msg_init(struct ipc_msg *m, enum ipc_sensor sensor, uint32_t incarnation,
                  uint32_t seq)
{
    memset(m, 0, sizeof *m);
    m->magic = IPC_MAGIC;
    m->version = IPC_VERSION;
    m->sensor = (uint16_t)sensor;
    m->incarnation = incarnation;
    m->seq = seq;
}

void ipc_set_reason(struct ipc_msg *m, const char *why)
{
    memset(m->reason, 0, sizeof m->reason);
    if (why)
        memcpy(m->reason, why, strnlen(why, sizeof m->reason - 1));
}

static bool all_zero(const uint8_t *p, size_t n)
{
    for (size_t i = 0; i < n; i++)
        if (p[i] != 0)
            return false;
    return true;
}

/* Statuses a worker may send. ABORTED never travels: a worker that is
 * told to stop just stops, so an "aborted" reading would end the hub's loop. */
static bool camera_status_ok(int32_t s)
{
    return s >= CAM_OK && s <= CAM_E_IMAGE && s != CAM_E_ABORTED;
}

static bool soil_status_ok(uint8_t kind, int32_t s)
{
    if (kind == IPC_SOIL_I2C)
        return s >= SOIL_I2C_OK && s <= SOIL_I2C_E_IO;
    return s >= SOIL_OK && s <= SOIL_E_PARSE && s != SOIL_E_ABORTED;
}

static enum ipc_check check_payload(const struct ipc_msg *m)
{
    if (m->sensor == IPC_SENSOR_CAMERA) {
        if (!camera_status_ok(m->status))
            return IPC_E_FIELD;
        if (m->soil_raw != 0 || m->temp_x10 != 0 || m->temp_valid != 0 || m->soil_kind != 0)
            return IPC_E_PAYLOAD;
        if (m->status != CAM_OK)
            return m->light == 0 ? IPC_VALID : IPC_E_PAYLOAD;
        return m->light >= 0 && m->light <= LIGHT_LEVEL_MAX ? IPC_VALID : IPC_E_PAYLOAD;
    }
    if (m->light != 0 || (m->soil_kind != IPC_SOIL_I2C && m->soil_kind != IPC_SOIL_GPIO))
        return IPC_E_PAYLOAD;
    if (!soil_status_ok(m->soil_kind, m->status))
        return IPC_E_FIELD;
    if (m->temp_valid > 1 || (!m->temp_valid && m->temp_x10 != 0))
        return IPC_E_PAYLOAD;
    if (m->temp_valid && (m->temp_x10 < IPC_TEMP_MIN_X10 || m->temp_x10 > IPC_TEMP_MAX_X10))
        return IPC_E_PAYLOAD;
    if (m->status != 0)
        return m->soil_raw == 0 && !m->temp_valid ? IPC_VALID : IPC_E_PAYLOAD;
    int32_t max = m->soil_kind == IPC_SOIL_I2C ? SOIL_I2C_RAW_MAX : 1;
    if (m->soil_kind == IPC_SOIL_GPIO && m->temp_valid)
        return IPC_E_PAYLOAD;
    return m->soil_raw >= 0 && m->soil_raw <= max ? IPC_VALID : IPC_E_PAYLOAD;
}

enum ipc_check ipc_validate(const void *buf, size_t len, struct ipc_msg *out)
{
    struct ipc_msg m;
    if (!buf || len != sizeof m)
        return IPC_E_SIZE;
    memcpy(&m, buf, sizeof m);  /* never trust the alignment of `buf` */
    if (m.magic != IPC_MAGIC)
        return IPC_E_MAGIC;
    if (m.version != IPC_VERSION)
        return IPC_E_VERSION;
    if (m.sensor < 1 || m.sensor > IPC_SENSOR_COUNT)
        return IPC_E_SENSOR;
    if (memchr(m.reason, '\0', sizeof m.reason) == NULL)
        return IPC_E_TEXT;
    if (m.reserved0 != 0 || !all_zero(m.reserved1, sizeof m.reserved1)
        || m.incarnation == 0 || m.seq == 0
        || m.t_sched < 0 || m.t_start < 0 || m.t_done < m.t_start)
        return IPC_E_FIELD;
    enum ipc_check c = check_payload(&m);
    if (c == IPC_VALID && out)
        *out = m;
    return c;
}

const char *ipc_check_str(enum ipc_check c)
{
    switch (c) {
    case IPC_VALID:     return "valid";
    case IPC_E_SIZE:    return "wrong size";
    case IPC_E_MAGIC:   return "bad magic";
    case IPC_E_VERSION: return "bad version";
    case IPC_E_SENSOR:  return "bad sensor id";
    case IPC_E_TEXT:    return "unterminated reason";
    case IPC_E_FIELD:   return "bad header field";
    case IPC_E_PAYLOAD: return "payload out of range";
    }
    return "unknown";
}

int ipc_addr(const char *path, struct sockaddr_un *addr, socklen_t *addr_len)
{
    size_t n = strlen(path);
    if (n == 0 || n >= sizeof addr->sun_path) {
        errno = ENAMETOOLONG;
        return -1;
    }
    memset(addr, 0, sizeof *addr);
    addr->sun_family = AF_UNIX;
    memcpy(addr->sun_path, path, n + 1);
    *addr_len = (socklen_t)(offsetof(struct sockaddr_un, sun_path) + n + 1);
    return 0;
}

int ipc_default_path(char *out, size_t len)
{
    char cwd[PATH_MAX];
    if (!getcwd(cwd, sizeof cwd))
        return -1;
    int n = snprintf(out, len, "%s/%s", cwd, IPC_SOCK_PATH);
    if (n < 0 || (size_t)n >= len) {
        errno = ENAMETOOLONG;
        return -1;
    }
    return 0;
}

int ipc_bind(const char *path, int *fd_out)
{
    struct sockaddr_un addr;
    socklen_t alen;
    if (ipc_addr(path, &addr, &alen) != 0)
        return -1;
    int fd = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (fd < 0)
        return -1;
    /* Stale file from a hub that died: safe to remove, see header. */
    if (unlink(path) != 0 && errno != ENOENT) {
        int e = errno;
        close(fd);
        errno = e;
        return -1;
    }
    /* umask, not chmod after bind: no window where the socket is 0644-ish. */
    mode_t old = umask(0177);
    int rc = bind(fd, (const struct sockaddr *)&addr, alen);
    int e = errno;
    umask(old);
    if (rc != 0) {
        close(fd);
        errno = e;
        return -1;
    }
    *fd_out = fd;
    return 0;
}

int ipc_sender_open(int *fd_out)
{
    int fd = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (fd < 0)
        return -1;
    *fd_out = fd;
    return 0;
}

static enum ipc_send_result send_dgram(int fd, const struct sockaddr_un *addr,
                                       socklen_t addr_len, const void *m, size_t size)
{
    for (;;) {
        ssize_t n = sendto(fd, m, size, MSG_DONTWAIT | MSG_NOSIGNAL,
                           (const struct sockaddr *)addr, addr_len);
        if (n == (ssize_t)size)
            return IPC_SENT;
        if (n >= 0) {        /* datagrams are all or nothing; cannot happen */
            errno = EMSGSIZE;
            return IPC_SEND_ERROR;
        }
        if (errno == EINTR)
            continue;
        if (errno == ENOENT || errno == ECONNREFUSED || errno == EAGAIN
            || errno == EWOULDBLOCK)
            return IPC_DROPPED;
        return IPC_SEND_ERROR;
    }
}

enum ipc_send_result ipc_send(int fd, const struct sockaddr_un *addr, socklen_t addr_len,
                              const struct ipc_msg *m)
{
    return send_dgram(fd, addr, addr_len, m, sizeof *m);
}

int ipc_recv(int fd, struct ipc_msg *out, enum ipc_check *why_bad)
{
    /* One spare byte, plus MSG_TRUNC so an oversized datagram reports its
     * real length instead of passing as a cut-down valid one. */
    unsigned char buf[sizeof(struct ipc_msg) + 1];
    for (;;) {
        ssize_t n = recv(fd, buf, sizeof buf, MSG_DONTWAIT | MSG_TRUNC);
        if (n < 0 && errno == EINTR)
            continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
            return 0;
        if (n < 0)
            return -1;
        enum ipc_check c = ipc_validate(buf, (size_t)n, out);
        if (c == IPC_VALID)
            return 1;
        if (why_bad)
            *why_bad = c;
        return 2;
    }
}

void ipc_whb_init(struct ipc_whb *h, enum ipc_sensor sensor, uint32_t incarnation,
                  int32_t pid, int64_t rss_kb, int64_t t_sent)
{
    memset(h, 0, sizeof *h);
    h->magic = IPC_WHB_MAGIC;
    h->version = IPC_WHB_VERSION;
    h->sensor = (uint16_t)sensor;
    h->incarnation = incarnation;
    h->pid = pid;
    h->rss_kb = rss_kb;
    h->t_sent = t_sent;
}

enum ipc_check ipc_whb_validate(const void *buf, size_t len, struct ipc_whb *out)
{
    struct ipc_whb h;
    if (!buf || len != sizeof h)
        return IPC_E_SIZE;
    memcpy(&h, buf, sizeof h);
    if (h.magic != IPC_WHB_MAGIC)
        return IPC_E_MAGIC;
    if (h.version != IPC_WHB_VERSION)
        return IPC_E_VERSION;
    if (h.sensor < 1 || h.sensor > IPC_SENSOR_COUNT)
        return IPC_E_SENSOR;
    if (h.incarnation == 0 || h.pid <= 0 || h.t_sent < 0)
        return IPC_E_FIELD;
    if (h.rss_kb < -1)
        return IPC_E_PAYLOAD;
    if (out)
        *out = h;
    return IPC_VALID;
}

enum ipc_send_result ipc_send_whb(int fd, const struct sockaddr_un *addr, socklen_t addr_len,
                                  const struct ipc_whb *h)
{
    return send_dgram(fd, addr, addr_len, h, sizeof *h);
}

int ipc_recv_any(int fd, struct ipc_msg *out, struct ipc_whb *hb, enum ipc_check *why_bad)
{
    unsigned char buf[sizeof(struct ipc_msg) + 1];  /* the larger of the two, plus one */
    static_assert(sizeof(struct ipc_msg) >= sizeof(struct ipc_whb), "buffer size");
    for (;;) {
        ssize_t n = recv(fd, buf, sizeof buf, MSG_DONTWAIT | MSG_TRUNC);
        if (n < 0 && errno == EINTR)
            continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
            return 0;
        if (n < 0)
            return -1;
        size_t len = (size_t)n < sizeof buf ? (size_t)n : sizeof buf;
        uint32_t magic = 0;
        if (len >= sizeof magic)
            memcpy(&magic, buf, sizeof magic);
        enum ipc_check c = magic == IPC_WHB_MAGIC ? ipc_whb_validate(buf, (size_t)n, hb)
                                                  : ipc_validate(buf, (size_t)n, out);
        if (c == IPC_VALID)
            return magic == IPC_WHB_MAGIC ? 3 : 1;
        if (why_bad)
            *why_bad = c;
        return 2;
    }
}
