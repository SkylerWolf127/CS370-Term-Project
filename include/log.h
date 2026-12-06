#ifndef PLANTSENSE_LOG_H
#define PLANTSENSE_LOG_H

#include <stdio.h>
#include <time.h>

#include "daylight.h"
#include "light.h"
#include "soil.h"
#include "soil_i2c.h"

/* fsync-shaped, so a test can count or fail the session log's syncs. */
typedef int (*log_sync_fn)(int fd);
/* NULL restores the real fsync. */
void log_set_sync(log_sync_fn fn);

#define LOG_DIR      "logs"
#define LOG_LINE_MAX 320  /* light part + soil part */
#define LOG_PATH_MAX 256

/* One file per run: <dir>/session_YYYYMMDD_HHMMSS.txt */
struct session_log {
    FILE *fp;
    char path[LOG_PATH_MAX];
};

/* Creates `dir` if missing. Returns 0, or -1 with errno set. */
int log_open(struct session_log *log, const char *dir, time_t started);
int log_close(struct session_log *log);

/* "2026-10-26T16:05:00 level=42.1337 avg=41.9020 NEEDS MORE LIGHT" */
void log_format_reading(char *buf, size_t len, time_t when, fixed4_t level,
                        fixed4_t avg, enum light_verdict v);
/* Day/night mode: same shape, any verdict text, and avg=NA when `avg` is
 * NULL (night before any daytime reading). */
void log_format_reading_str(char *buf, size_t len, time_t when, fixed4_t level,
                            const fixed4_t *avg, const char *verdict);
/* Append " now=BRIGHT light_today=2.5h/6.0h" (hours rounded down). */
void log_append_daylight(char *buf, size_t len, enum daylight_now now,
                         int64_t today_s, int32_t goal_tenths);
/* "2026-12-02T16:36:00 DAY SUMMARY light=4.1h/6.0h NEEDS MORE LIGHT" */
void log_format_day_summary(char *buf, size_t len, time_t when, int64_t total_s,
                            int32_t goal_tenths, bool met);
/* "2026-12-02T10:30:00 CLOCK local=2026-12-02 10:30:00 utc_offset=-0700 ..." */
void log_format_clock(char *buf, size_t len, time_t when);
/* "2026-10-26T16:05:00 ERROR capture failed: <reason>" */
void log_format_failure(char *buf, size_t len, time_t when, const char *reason);
/* Append " soil=DRY raw=1 NEEDS WATER", or " soil=ERROR(<reason>)" when
 * soil_rc is nonzero, to a line made by one of the two above. */
void log_append_soil(char *buf, size_t len, int soil_rc, soil_state_t state);
/* I2C backend: append " soil=57.1234 raw=412 temp=21.5 SOIL OK" (temp=NA
 * when !r->temp_ok), or " soil=ERROR(<err>)" when `err` is non-NULL. */
void log_append_soil_i2c(char *buf, size_t len, const char *err,
                         const struct soil_i2c_reading *r, const char *verdict);

/* Fusion on: append " plant=<STATUS>" to the finished tick line. */
void log_append_plant(char *buf, size_t len, const char *status);
/* Then " eta=<eta> dry_bright=<rate|NA>%/h dry_other=<rate|NA>%/h", inserted
 * before a trailing '\n' if the line has one. A NULL rate prints NA (still
 * learning). Too long for `len`: the line is left unchanged. */
void log_append_drying(char *buf, size_t len, const char *eta, const fixed4_t *bright,
                       const fixed4_t *other);

/* "... EVENT sensor=soil state=LOST ticks=3 reason=<reason>" */
void log_format_event_lost(char *buf, size_t len, time_t when, const char *sensor,
                           int ticks, const char *reason);
/* "... EVENT sensor=soil state=RECOVERED down_for=240s" */
void log_format_event_recovered(char *buf, size_t len, time_t when, const char *sensor,
                                int64_t down_for);
/* "... EVENT clock=BEHIND delta=37" (what: BEHIND or STEPPED) */
void log_format_event_clock(char *buf, size_t len, time_t when, const char *what,
                            int64_t delta);
/* "... RECOVERY previous run ended uncleanly last_tick=... session=... gap=552s
 * light_today=restored(2.5h)[ partial_last_line=yes]" */
void log_format_recovery(char *buf, size_t len, time_t when, int64_t last_tick,
                         const char *session, int64_t gap, const char *light_today,
                         bool partial_last_line);
/* "<timestamp> <text>" */
void log_format_note(char *buf, size_t len, time_t when, const char *text);

/*
 * Append one line (no trailing newline needed), then flush and fsync.
 * 0 ok; -1 write or flush failed; 1 written and flushed but fsync failed
 * (reported by the caller, never fatal: the line survives a crash, just
 * not necessarily a power cut).
 */
int log_write_line(struct session_log *log, const char *line);

/* Newest <dir>/session_*.txt. 0 found, 1 none, -1 error. */
int log_find_newest(const char *dir, char *out, size_t len);

/* Copy a file to `out`. 0 ok, -1 error. */
int log_print_file(const char *path, FILE *out);

#endif
