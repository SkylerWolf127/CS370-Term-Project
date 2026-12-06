#ifndef PLANTSENSE_METRICS_H
#define PLANTSENSE_METRICS_H

/*
 * --metrics: timing rows for the evaluation experiments (experiments/),
 * appended to logs/metrics_<YYYYMMDD_HHMMSS>.csv. CLI only, never a config
 * key, and it never touches the session log. All times are CLOCK_MONOTONIC
 * ns, comparable across processes and restarts within one boot.
 *
 *   # start,role,pid,mono                      each process that opens the file
 *   read,model,sensor,incarnation,seq,t_sched,t_start,t_done,ok,err
 *   recv,sensor,incarnation,seq,t_done,t_recv                (hub only)
 *   tick,tick_no,t_tick,cam_used,soil_used,cam_inc,soil_inc
 *
 * cam_used / soil_used are the seq of the reading a tick consumed, or -1
 * (none); cam_inc / soil_inc its incarnation (0 with none). In the
 * in-process model a tick's t_sched is the scheduled start of that tick,
 * so soil lateness (t_start - t_sched) includes the camera's time.
 *
 * Several processes append to one file (multi): every row is a single
 * write(2) on an O_APPEND descriptor, so rows never interleave.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <time.h>

#define METRICS_LINE_MAX 192

enum metrics_role {
    METRICS_OFF = 0,
    METRICS_INPROC,  /* the single-process loop: read and tick rows */
    METRICS_SUPER,   /* creates the file; writes no rows */
    METRICS_HUB,     /* recv and tick rows */
    METRICS_WORKER,  /* read rows */
};

/* "logs/metrics_20261205_204426.csv" for `started` (local time). */
void metrics_default_path(char *buf, size_t len, time_t started);

/*
 * Open `path` for appending (O_APPEND | O_CREAT | O_CLOEXEC). With
 * `header`, first the column comment lines. Then a "# start" line. 0 ok,
 * -1 with errno set (and metrics stay off).
 */
int metrics_open(const char *path, enum metrics_role role, bool header);
void metrics_close(void);
enum metrics_role metrics_role(void);

/* CLOCK_MONOTONIC ns when the in-process rows are on, else 0 (no syscall). */
int64_t metrics_stamp(void);

/* Pure formatters, each producing one '\n'-terminated row. Return the length. */
int metrics_format_read(char *buf, size_t len, const char *model, const char *sensor,
                        uint32_t incarnation, uint32_t seq, int64_t t_sched,
                        int64_t t_start, int64_t t_done, bool ok, int err);
int metrics_format_recv(char *buf, size_t len, const char *sensor, uint32_t incarnation,
                        uint32_t seq, int64_t t_done, int64_t t_recv);
int metrics_format_tick(char *buf, size_t len, uint64_t tick_no, int64_t t_tick,
                        int64_t cam_used, int64_t soil_used, uint32_t cam_inc,
                        uint32_t soil_inc);

/* One row, one write(2). A failure is reported on stderr once, never fatal. */
void metrics_write(const char *row);

/* In-process model: one tick's timestamps (metrics_stamp() values). */
struct metrics_inproc {
    int64_t t_sched, cam_start, cam_done, soil_start, soil_done;
};
/* Both read rows and the tick row for that tick. No-op unless METRICS_INPROC. */
void metrics_inproc_tick(const struct metrics_inproc *t, int cam_status, int soil_status);

#endif
