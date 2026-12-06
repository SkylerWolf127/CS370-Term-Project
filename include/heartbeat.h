#ifndef PLANTSENSE_HEARTBEAT_H
#define PLANTSENSE_HEARTBEAT_H

/*
 * Soak heartbeat: proof in the logs that a process is alive, how much memory
 * it holds, and running event counts. Pure pieces live here (parsing,
 * schedule, formatting); the session-log writers are monitor.c (hub and
 * in-process loop) and supervisor.c (logs/supervisor.log).
 *
 *   HEARTBEAT_INTERVAL_S   default period. CLI-only override, for testing in
 *                          seconds on the Pi (deliberately not in usage()):
 *     plantsense --monitor --heartbeat-s N      (N >= 1)
 *   The supervisor forwards "--heartbeat-s N" to the hub and both workers.
 *
 * Schedule: one heartbeat reason=start right after start-up recovery, then
 * periodic ones on absolute CLOCK_MONOTONIC deadlines (start + k * interval,
 * no drift), and reason=stop on a clean exit. A process that stalled past a
 * deadline emits once and resumes at now + interval: never a burst.
 *
 * Enabled only by the production entry points (hub, in-process --monitor,
 * supervisor, workers). Disabled, every log line and the state file are
 * byte-identical to the pre-heartbeat program.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <time.h>

#define HEARTBEAT_INTERVAL_S   1800
#define HEARTBEAT_INTERVAL_MAX 86400
#define HB_LINE_MAX            768
/* Workers report their own RSS this often: min(60, heartbeat interval). */
#define WORKER_HB_MAX_S        60
#define WORKER_HB_S(hb_s)      ((hb_s) < WORKER_HB_MAX_S ? (hb_s) : WORKER_HB_MAX_S)
/* A worker silent longer than this prints pid=NA rss_kb=NA age=NA. */
#define WORKER_HB_STALE_S(hb_s) (3 * (int64_t)WORKER_HB_S(hb_s))

/* "--heartbeat-s" value: decimal 1..HEARTBEAT_INTERVAL_MAX only. 0 ok, -1 not. */
int hb_parse_interval(const char *s, int *out);

/*
 * One "Key:   <n> kB" line of /proc/<pid>/status text. 0 and *out_kb set,
 * or -1: key missing, value missing or not a number, unit not exactly
 * "kB", negative, or larger than INT64_MAX. Never reads past the NUL.
 */
int parse_status_kb(const char *text, const char *key, int64_t *out_kb);

/* VmRSS and VmHWM of this process from /proc/self/status. No heap.
 * 0 ok; -1 (both set to -1) if the file or either key could not be read. */
int hb_read_self(int64_t *rss_kb, int64_t *hwm_kb);

/*
 * The deadline after `deadline` has fired at `now`: deadline + interval,
 * or, if the process stalled past that too, now + interval (so a stall
 * yields exactly one heartbeat, never a burst of catch-up ones).
 */
int64_t next_heartbeat_deadline(int64_t deadline, int64_t now, int64_t interval);

/*
 * Running event counts. Each one is incremented in the function that
 * formats and writes its line, so the log and the counts cannot disagree.
 * Persisted in state/state.txt as cnt_<name> keys with every state write,
 * so totals run across restarts; a crash loses at most the events since
 * the last state write (one tick).
 */
#define HB_COUNTERS(X)                                                              \
    X(ticks) X(light_err) X(soil_err) X(lost) X(recovered) X(recovery) X(watering)  \
    X(plant_changes) X(drying_fast) X(config_reloaded) X(config_rejected)           \
    X(clock_events) X(worker_restarts) X(ipc_malformed) X(fsync_err)                \
    X(log_write_err) X(rss_read_err) X(day_summaries) X(events)

struct hb_counters {
#define HB_FIELD(name) uint64_t name;
    HB_COUNTERS(HB_FIELD)
#undef HB_FIELD
};

/* HB_C_ticks, HB_C_light_err, ...: the same order as the fields. */
enum hb_counter_id {
#define HB_ID(name) HB_C_##name,
    HB_COUNTERS(HB_ID)
#undef HB_ID
    HB_C_COUNT
};
/* The field for `id`. */
uint64_t *hb_counter(struct hb_counters *c, enum hb_counter_id id);

/* For iterating: field names and offsets, in declaration order. */
struct hb_counter_desc {
    const char *name;
    size_t offset;
};
extern const struct hb_counter_desc HB_COUNTER_DESC[];
extern const size_t HB_COUNTER_N;

/* A worker as the hub last heard from it. !known: prints NA everywhere. */
struct hb_worker {
    const char *name;   /* "camera", "soil" */
    bool known;
    int32_t pid;
    int64_t rss_kb;     /* -1: the worker could not read its own */
    int64_t age_s;
};

struct hb_session {
    time_t when;
    uint64_t seq;
    const char *reason;   /* start, periodic, stop */
    int32_t pid;
    int64_t uptime_s;
    uint64_t starts;
    int64_t rss_kb, hwm_kb;  /* -1: NA */
    const struct hb_worker *workers;  /* NULL (in-process): no worker parts */
    int n_workers;
    const struct hb_counters *c;
};

/* The hub / in-process heartbeat line, no trailing newline. Returns the
 * length, or -1 if it does not fit in `len`. */
int hb_format_session(char *buf, size_t len, const struct hb_session *h);

struct hb_child {
    const char *name;   /* "hub", "camera", "soil" */
    int32_t pid;        /* <= 0: not running, prints pid=NA */
    int restarts;
};

struct hb_super {
    time_t when;
    uint64_t seq;
    const char *reason;
    int32_t pid;
    int64_t uptime_s;
    int64_t rss_kb, hwm_kb;
    const struct hb_child *children;
    int n_children;
};

/* The supervisor's heartbeat line, no trailing newline. Length or -1. */
int hb_format_super(char *buf, size_t len, const struct hb_super *h);

#endif
