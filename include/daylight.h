#ifndef PLANTSENSE_DAYLIGHT_H
#define PLANTSENSE_DAYLIGHT_H

/*
 * Day/night-aware light accounting. Pure logic: no clock, no I/O. The
 * capture loop reads the clock once per tick and passes it in, so tests
 * drive everything with a fake clock.
 *
 * Opt-in: with sunrise/sunset unset (the default) none of this runs and
 * the monitor behaves exactly as before.
 *
 * Limitations (by design, documented here so nobody is surprised):
 *  - Trusts the Pi's local clock. A wrong clock means wrong day/night.
 *  - Persistence: the monitor saves today's total in state/state.txt and
 *    restores it after a restart only if the date matches and the clock
 *    passed its sanity check; otherwise it starts at zero.
 *  - A missed or failed tick counts as zero light.
 *  - Overnight windows (sunset before sunrise) are not supported.
 *  - "Too much light" is not judged in this mode.
 */

#include <signal.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "light.h"

#define DAY_MINUTES 1440

/* A daytime reading >= optimal - LIGHT_BAND counts as bright. 5.0000. */
#define LIGHT_BAND ((fixed4_t)50000)

#define LIGHT_HOURS_MIN_TENTHS     1    /* 0.1 h */
#define LIGHT_HOURS_MAX_TENTHS     240  /* 24.0 h */
#define LIGHT_HOURS_DEFAULT_TENTHS 60   /* 6.0 h */

/* Baseline capture: frames averaged, and the warning thresholds. */
#define BASELINE_FRAMES    3
#define BASELINE_SATURATED ((fixed4_t)950000)  /* 95.0000 */
#define BASELINE_DARK      ((fixed4_t)50000)   /*  5.0000 */

/* New settings live here, apart from struct config / struct soil_config. */
struct daylight_config {
    bool enabled;          /* sunrise and sunset both set */
    int sunrise_min;       /* minutes since local midnight, 0..1439 */
    int sunset_min;        /* > sunrise_min */
    int32_t light_tenths;  /* goal, tenths of an hour, 1..240 */
};

/* Local time as the logic sees it. date is any number that changes once
 * per local day (we use YYYYMMDD). */
struct daylight_clock {
    int32_t date;
    int minutes;  /* 0..1439 */
};

struct daylight_state {
    int64_t today_s;     /* seconds of bright light counted today */
    int32_t date;        /* date the total belongs to; 0 = none yet */
    bool had_day_tick;   /* a daytime tick happened on `date` */
    bool summary_done;   /* DAY SUMMARY already written for `date` */
};

enum daylight_now { DAYLIGHT_NIGHT, DAYLIGHT_BRIGHT, DAYLIGHT_DIM, DAYLIGHT_FAILED };

enum daylight_verdict {
    DAYLIGHT_V_NIGHT,
    DAYLIGHT_V_MET,        /* LIGHT GOAL MET */
    DAYLIGHT_V_MORE,       /* NEEDS MORE LIGHT: cannot be met today */
    DAYLIGHT_V_OK,         /* LIGHT OK: still achievable */
};

/* What one tick produced. If summary is set, write a DAY SUMMARY line
 * (for the day just ended) before this tick's line. */
struct daylight_tick {
    enum daylight_now now;
    enum daylight_verdict verdict;
    bool summary;
    int64_t summary_s;   /* that day's total */
    bool summary_met;
};

void daylight_defaults(struct daylight_config *d);

/* "HH:MM", exactly two digits each, 00:00..23:59, whitespace around ok. */
int daylight_parse_hhmm(const char *s, int *minutes);
/* "6", "6.5": 0.1..24.0, at most one decimal -> tenths of an hour. */
int daylight_parse_hours(const char *s, int32_t *tenths);
/* 420 -> "07:00". Returns buf. */
char *daylight_format_hhmm(int minutes, char *buf, size_t len);
/* Tenths of an hour -> "6.0". Returns buf. */
char *daylight_format_tenths(int32_t tenths, char *buf, size_t len);
/* Seconds -> tenths of an hour, rounded DOWN so we never overstate light. */
int32_t daylight_seconds_to_tenths(int64_t s);

/* The bright-tick predicate: level >= optimal - LIGHT_BAND. */
bool daylight_is_bright(fixed4_t level, fixed4_t optimal);

/* Exactly sunrise is day; exactly sunset is night. */
bool is_daytime(int now_minutes, int sunrise, int sunset);

/* Verdict for a daytime tick, all in whole seconds. */
enum daylight_verdict daylight_verdict(int64_t today_s, int32_t goal_tenths,
                                       int now_minutes, int sunset);
const char *daylight_verdict_str(enum daylight_verdict v);
const char *daylight_now_str(enum daylight_now n);

void daylight_state_init(struct daylight_state *st);

/*
 * Advance one tick. `captured` false means the camera failed this tick
 * (adds nothing). A captured daytime reading goes into `stats` (the running
 * average); a night reading does not, so avg carries over unchanged. A
 * bright daytime tick adds interval_s to today's total.
 * Returns -1 if `stats` rejected the reading (the tick then counts as
 * failed), else 0.
 */
int daylight_step(struct daylight_state *st, const struct daylight_config *cfg,
                  struct light_stats *stats, fixed4_t optimal, int interval_s,
                  struct daylight_clock now, bool captured, fixed4_t level,
                  struct daylight_tick *out);

/* Same signature as camera_measure, so tests can pass a fake. */
typedef int (*baseline_capture_fn)(fixed4_t *level, int timeout_ms,
                                   const volatile sig_atomic_t *abort_flag,
                                   char *why, size_t why_len);

/*
 * BASELINE_FRAMES captures -> integer mean, rounded half up once at the
 * 4th decimal. Returns 0 (CAM_OK) or the first failing frame's status;
 * any failed frame fails the whole capture. A nonzero *abort_flag between
 * frames stops early with `aborted_status`. -1 if a frame is out of range.
 */
int baseline_capture(baseline_capture_fn capture, int timeout_ms,
                     const volatile sig_atomic_t *abort_flag, int aborted_status,
                     fixed4_t *out, char *why, size_t why_len);

/* 1 if >= BASELINE_SATURATED, -1 if <= BASELINE_DARK, else 0. */
int baseline_warning(fixed4_t level);

#endif
