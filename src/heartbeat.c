#define _POSIX_C_SOURCE 200809L

#include "heartbeat.h"

#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "log.h"

#define HB_DESC(name) { #name, offsetof(struct hb_counters, name) },
const struct hb_counter_desc HB_COUNTER_DESC[] = { HB_COUNTERS(HB_DESC) };
#undef HB_DESC
const size_t HB_COUNTER_N = sizeof HB_COUNTER_DESC / sizeof HB_COUNTER_DESC[0];

uint64_t *hb_counter(struct hb_counters *c, enum hb_counter_id id)
{
    return (uint64_t *)((char *)c + HB_COUNTER_DESC[id].offset);
}

int hb_parse_interval(const char *s, int *out)
{
    if (!s || *s < '0' || *s > '9')
        return -1;
    long v = 0;
    for (; *s >= '0' && *s <= '9'; s++) {
        v = v * 10 + (*s - '0');
        if (v > HEARTBEAT_INTERVAL_MAX)
            return -1;
    }
    if (*s != '\0' || v < 1)
        return -1;
    *out = (int)v;
    return 0;
}

int parse_status_kb(const char *text, const char *key, int64_t *out_kb)
{
    size_t klen = strlen(key);
    if (!text || klen == 0)
        return -1;
    const char *p = text;
    for (;;) {  /* find "<key>:" at the start of a line */
        if (strncmp(p, key, klen) == 0 && p[klen] == ':')
            break;
        p = strchr(p, '\n');
        if (!p)
            return -1;
        p++;
    }
    p += klen + 1;
    while (*p == ' ' || *p == '\t')
        p++;
    if (*p < '0' || *p > '9')  /* also rejects '-' and an empty value */
        return -1;
    int64_t v = 0;
    for (; *p >= '0' && *p <= '9'; p++) {
        int d = *p - '0';
        if (v > (INT64_MAX - d) / 10)
            return -1;
        v = v * 10 + d;
    }
    if (*p != ' ' && *p != '\t')
        return -1;
    while (*p == ' ' || *p == '\t')
        p++;
    if (strncmp(p, "kB", 2) != 0 || (p[2] != '\n' && p[2] != '\0'))
        return -1;
    *out_kb = v;
    return 0;
}

int hb_read_self(int64_t *rss_kb, int64_t *hwm_kb)
{
    *rss_kb = *hwm_kb = -1;
    char buf[4096];  /* /proc/self/status is ~1.5 kB */
    int fd = open("/proc/self/status", O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return -1;
    size_t got = 0;
    for (;;) {
        ssize_t n = read(fd, buf + got, sizeof buf - 1 - got);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            break;
        got += (size_t)n;
        if (got == sizeof buf - 1)
            break;
    }
    close(fd);
    buf[got] = '\0';
    int64_t r, h;
    if (parse_status_kb(buf, "VmRSS", &r) != 0 || parse_status_kb(buf, "VmHWM", &h) != 0)
        return -1;
    *rss_kb = r;
    *hwm_kb = h;
    return 0;
}

int64_t next_heartbeat_deadline(int64_t deadline, int64_t now, int64_t interval)
{
    int64_t next = deadline + interval;
    return next > now ? next : now + interval;
}

/* Append printf output at *used; false once it no longer fits. */
static bool add(char *buf, size_t len, size_t *used, const char *fmt, ...)
    __attribute__((format(printf, 4, 5)));
static bool add(char *buf, size_t len, size_t *used, const char *fmt, ...)
{
    if (*used >= len)
        return false;
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf + *used, len - *used, fmt, ap);
    va_end(ap);
    if (n < 0 || (size_t)n >= len - *used) {
        *used = len;
        return false;
    }
    *used += (size_t)n;
    return true;
}

static void kb(char *out, size_t len, int64_t v)
{
    if (v < 0)
        snprintf(out, len, "NA");
    else
        snprintf(out, len, "%lld", (long long)v);
}

static int finish(char *buf, size_t len, time_t when, const char *body, size_t used)
{
    if (used >= HB_LINE_MAX)
        return -1;
    char ts[32];
    log_format_note(ts, sizeof ts, when, "");  /* "<timestamp> " */
    int n = snprintf(buf, len, "%s%s", ts, body);
    return n < 0 || (size_t)n >= len ? -1 : n;
}

int hb_format_session(char *buf, size_t len, const struct hb_session *h)
{
    char body[HB_LINE_MAX], r[24], w[24];
    size_t used = 0;
    kb(r, sizeof r, h->rss_kb);
    kb(w, sizeof w, h->hwm_kb);
    add(body, sizeof body, &used,
        "HEARTBEAT seq=%llu reason=%s pid=%d uptime=%llds starts=%llu rss_kb=%s hwm_kb=%s",
        (unsigned long long)h->seq, h->reason, (int)h->pid, (long long)h->uptime_s,
        (unsigned long long)h->starts, r, w);
    for (int i = 0; h->workers && i < h->n_workers; i++) {
        const struct hb_worker *wk = &h->workers[i];
        if (!wk->known) {
            add(body, sizeof body, &used, " %s(pid=NA rss_kb=NA age=NA)", wk->name);
            continue;
        }
        kb(r, sizeof r, wk->rss_kb);
        add(body, sizeof body, &used, " %s(pid=%d rss_kb=%s age=%llds)", wk->name,
            (int)wk->pid, r, (long long)wk->age_s);
    }
    /* The order is the spec's; log_write_err and rss_read_err go last. */
    static const char *const order[] = {
        "ticks", "light_err", "soil_err", "lost", "recovered", "recovery", "watering",
        "plant_changes", "drying_fast", "config_reloaded", "config_rejected", "clock_events",
        "worker_restarts", "ipc_malformed", "fsync_err", "day_summaries", "events",
        "log_write_err", "rss_read_err",
    };
    static_assert(sizeof order / sizeof order[0]
                      == sizeof(struct hb_counters) / sizeof(uint64_t),
                  "every counter appears in the heartbeat line");
    for (size_t i = 0; i < sizeof order / sizeof order[0]; i++)
        for (size_t k = 0; k < HB_COUNTER_N; k++)
            if (strcmp(HB_COUNTER_DESC[k].name, order[i]) == 0) {
                uint64_t v;
                memcpy(&v, (const char *)h->c + HB_COUNTER_DESC[k].offset, sizeof v);
                add(body, sizeof body, &used, " %s=%llu", order[i], (unsigned long long)v);
            }
    return finish(buf, len, h->when, body, used);
}

int hb_format_super(char *buf, size_t len, const struct hb_super *h)
{
    char body[HB_LINE_MAX], r[24], w[24];
    size_t used = 0;
    kb(r, sizeof r, h->rss_kb);
    kb(w, sizeof w, h->hwm_kb);
    add(body, sizeof body, &used,
        "HEARTBEAT seq=%llu reason=%s role=supervisor pid=%d uptime=%llds rss_kb=%s hwm_kb=%s",
        (unsigned long long)h->seq, h->reason, (int)h->pid, (long long)h->uptime_s, r, w);
    for (int i = 0; i < h->n_children; i++) {
        const struct hb_child *c = &h->children[i];
        if (c->pid > 0)
            add(body, sizeof body, &used, " %s(pid=%d restarts=%d)", c->name, (int)c->pid,
                c->restarts);
        else
            add(body, sizeof body, &used, " %s(pid=NA restarts=%d)", c->name, c->restarts);
    }
    return finish(buf, len, h->when, body, used);
}
