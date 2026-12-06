#define _POSIX_C_SOURCE 200809L

#include "metrics.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static int g_fd = -1;
static enum metrics_role g_role = METRICS_OFF;
static bool g_warned;
static uint64_t g_inproc_ticks;

static int64_t mono(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000000 + ts.tv_nsec;
}

void metrics_default_path(char *buf, size_t len, time_t started)
{
    struct tm tm;
    char ts[32] = "unknown";
    if (localtime_r(&started, &tm))
        strftime(ts, sizeof ts, "%Y%m%d_%H%M%S", &tm);
    snprintf(buf, len, "logs/metrics_%s.csv", ts);
}

static const char *role_str(enum metrics_role r)
{
    switch (r) {
    case METRICS_INPROC: return "inproc";
    case METRICS_SUPER:  return "supervisor";
    case METRICS_HUB:    return "hub";
    case METRICS_WORKER: return "worker";
    case METRICS_OFF:    break;
    }
    return "off";
}

int metrics_open(const char *path, enum metrics_role role, bool header)
{
    metrics_close();
    int fd = open(path, O_WRONLY | O_APPEND | O_CREAT | O_CLOEXEC, 0644);
    if (fd < 0)
        return -1;
    g_fd = fd;
    g_role = role;
    g_warned = false;
    g_inproc_ticks = 0;
    if (header)
        metrics_write("# read,model,sensor,incarnation,seq,t_sched,t_start,t_done,ok,err\n"
                      "# recv,sensor,incarnation,seq,t_done,t_recv\n"
                      "# tick,tick_no,t_tick,cam_used,soil_used,cam_inc,soil_inc\n"
                      "# all times CLOCK_MONOTONIC ns\n");
    char row[METRICS_LINE_MAX];
    snprintf(row, sizeof row, "# start,%s,%d,%lld\n", role_str(role), (int)getpid(),
             (long long)mono());
    metrics_write(row);
    return 0;
}

void metrics_close(void)
{
    if (g_fd >= 0)
        close(g_fd);
    g_fd = -1;
    g_role = METRICS_OFF;
}

enum metrics_role metrics_role(void)
{
    return g_role;
}

int64_t metrics_stamp(void)
{
    return g_role == METRICS_INPROC ? mono() : 0;
}

static int fit(int n, size_t len)
{
    return n < 0 || (size_t)n >= len ? -1 : n;
}

int metrics_format_read(char *buf, size_t len, const char *model, const char *sensor,
                        uint32_t incarnation, uint32_t seq, int64_t t_sched,
                        int64_t t_start, int64_t t_done, bool ok, int err)
{
    return fit(snprintf(buf, len, "read,%s,%s,%u,%u,%lld,%lld,%lld,%d,%d\n", model, sensor,
                        (unsigned)incarnation, (unsigned)seq, (long long)t_sched,
                        (long long)t_start, (long long)t_done, ok ? 1 : 0, err), len);
}

int metrics_format_recv(char *buf, size_t len, const char *sensor, uint32_t incarnation,
                        uint32_t seq, int64_t t_done, int64_t t_recv)
{
    return fit(snprintf(buf, len, "recv,%s,%u,%u,%lld,%lld\n", sensor, (unsigned)incarnation,
                        (unsigned)seq, (long long)t_done, (long long)t_recv), len);
}

int metrics_format_tick(char *buf, size_t len, uint64_t tick_no, int64_t t_tick,
                        int64_t cam_used, int64_t soil_used, uint32_t cam_inc,
                        uint32_t soil_inc)
{
    return fit(snprintf(buf, len, "tick,%llu,%lld,%lld,%lld,%u,%u\n",
                        (unsigned long long)tick_no, (long long)t_tick, (long long)cam_used,
                        (long long)soil_used, (unsigned)cam_inc, (unsigned)soil_inc), len);
}

void metrics_write(const char *row)
{
    if (g_fd < 0)
        return;
    size_t n = strlen(row);
    ssize_t w;
    do
        w = write(g_fd, row, n);  /* whole row in one call: O_APPEND keeps rows intact */
    while (w < 0 && errno == EINTR);
    if (w != (ssize_t)n && !g_warned) {
        fprintf(stderr, "plantsense: writing metrics failed: %s (continuing without)\n",
                w < 0 ? strerror(errno) : "short write");
        g_warned = true;
    }
}

void metrics_inproc_tick(const struct metrics_inproc *t, int cam_status, int soil_status)
{
    if (g_role != METRICS_INPROC)
        return;
    uint32_t seq = (uint32_t)++g_inproc_ticks;
    char row[METRICS_LINE_MAX];
    if (metrics_format_read(row, sizeof row, "inproc", "camera", 1, seq, t->t_sched,
                            t->cam_start, t->cam_done, cam_status == 0, cam_status) > 0)
        metrics_write(row);
    if (metrics_format_read(row, sizeof row, "inproc", "soil", 1, seq, t->t_sched,
                            t->soil_start, t->soil_done, soil_status == 0, soil_status) > 0)
        metrics_write(row);
    if (metrics_format_tick(row, sizeof row, seq, t->t_sched, seq, seq, 1, 1) > 0)
        metrics_write(row);
}
