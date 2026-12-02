#define _POSIX_C_SOURCE 200809L

#include "monitor.h"

#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#include "camera.h"
#include "sig.h"
#include "soil.h"
#include "soil_i2c.h"

#define NAP_MS 200  /* bounds how long a signal can go unnoticed while idle */

/*
 * Today's light total. File-scope (not in struct monitor_state, which stays
 * unchanged) so it survives Ctrl-C -> menu -> monitor again. Not persisted
 * to disk: a fresh start mid-day begins at zero.
 */
static struct daylight_state g_day;

/* The only place day/night mode reads the clock. */
static struct daylight_clock local_clock(time_t now)
{
    struct daylight_clock c = { 0, 0 };
    struct tm tm;
    if (localtime_r(&now, &tm)) {
        c.date = (int32_t)((tm.tm_year + 1900) * 10000 + (tm.tm_mon + 1) * 100 + tm.tm_mday);
        c.minutes = tm.tm_hour * 60 + tm.tm_min;
    }
    return c;
}

void monitor_init(struct monitor_state *m)
{
    m->log.fp = NULL;
    m->log_open = false;
    light_stats_init(&m->stats);
    m->soil_id_checked = false;
    daylight_state_init(&g_day);
}

int monitor_close(struct monitor_state *m)
{
    if (!m->log_open)
        return 0;
    m->log_open = false;
    return log_close(&m->log);
}

/* Sleep up to `seconds`, waking early for a signal. */
static void wait_interval(int seconds)
{
    struct timespec start, now;
    clock_gettime(CLOCK_MONOTONIC, &start);
    for (;;) {
        if (sig_pending())
            return;
        clock_gettime(CLOCK_MONOTONIC, &now);
        long long ms = (now.tv_sec - start.tv_sec) * 1000LL
                     + (now.tv_nsec - start.tv_nsec) / 1000000;
        if (ms >= seconds * 1000LL)
            return;
        struct timespec nap = { 0, NAP_MS * 1000L * 1000L };
        nanosleep(&nap, NULL);
    }
}

static int emit(struct monitor_state *m, const char *line)
{
    puts(line);
    if (log_write_line(&m->log, line) != 0) {
        fprintf(stderr, "ERROR: writing %s: %s\n", m->log.path, strerror(errno));
        return -1;
    }
    return 0;
}

enum monitor_result monitor_run(struct monitor_state *m, const struct config *cfg,
                                const struct soil_config *soil_cfg,
                                const struct daylight_config *day)
{
    if (!m->log_open) {
        if (log_open(&m->log, LOG_DIR, time(NULL)) != 0) {
            fprintf(stderr, "ERROR: cannot open session log in %s/: %s\n",
                    LOG_DIR, strerror(errno));
            return MONITOR_E_IO;
        }
        m->log_open = true;
    }

    char opt[FIXED4_STR_LEN];
    printf("Monitoring every %d s (optimal %s), logging to %s\n"
           "Press Ctrl-C to return to the menu.\n",
           cfg->interval_s, fixed4_format(cfg->optimal_light, opt, sizeof opt),
           m->log.path);
    if (day->enabled) {
        /* A wrong clock is a failure mode of this feature: record what we see. */
        char line[LOG_LINE_MAX];
        log_format_clock(line, sizeof line, time(NULL));
        if (emit(m, line) != 0)
            return MONITOR_E_IO;
    }

    int failures = 0;
    for (;;) {
        if (sig_pending())
            break;

        fixed4_t level = 0;
        char why[160];
        char line[LOG_LINE_MAX];
        int rc = camera_measure(&level, CAM_TIMEOUT_MS, sig_flag(), why, sizeof why);
        time_t now = time(NULL);

        /* Day/night mode adds daytime readings to the average itself. */
        if (rc == CAM_OK && !day->enabled && light_stats_add(&m->stats, level) != 0) {
            snprintf(why, sizeof why, "reading out of range or history full");
            rc = CAM_E_IMAGE;
        }
        struct daylight_tick dt = { 0 };
        if (day->enabled && daylight_step(&g_day, day, &m->stats, cfg->optimal_light,
                                          cfg->interval_s, local_clock(now),
                                          rc == CAM_OK, level, &dt) != 0) {
            snprintf(why, sizeof why, "reading out of range or history full");
            rc = CAM_E_IMAGE;
        }
        if (rc == CAM_OK && day->enabled) {
            failures = 0;
            fixed4_t avg;
            bool have_avg = light_stats_avg(&m->stats, &avg) == 0;
            log_format_reading_str(line, sizeof line, now, level, have_avg ? &avg : NULL,
                                   daylight_verdict_str(dt.verdict));
        } else if (rc == CAM_OK) {
            failures = 0;
            fixed4_t avg = level;
            light_stats_avg(&m->stats, &avg);  /* count >= 1 here */
            log_format_reading(line, sizeof line, now, level, avg,
                               light_verdict(avg, cfg->optimal_light, LIGHT_DEADBAND));
        } else {
            log_format_failure(line, sizeof line, now, why);
        }

        /* Independent of the camera: either sensor can fail alone. */
        if (soil_cfg->backend == SOIL_BACKEND_GPIO) {
            soil_state_t soil = SOIL_WET;
            int soil_rc = soil_read(&soil_gpioget_ops, &soil);
            log_append_soil(line, sizeof line, soil_rc, soil);
        } else {
            struct soil_i2c_reading r;
            char swhy[128];
            if (soil_i2c_measure(&m->soil_id_checked, soil_cfg->dry_raw, soil_cfg->wet_raw,
                                 &r, swhy, sizeof swhy) == SOIL_I2C_OK)
                log_append_soil_i2c(line, sizeof line, NULL, &r,
                                    soil_i2c_verdict(r.moisture, soil_cfg->optimal,
                                                     SOIL_I2C_DEADBAND));
            else
                log_append_soil_i2c(line, sizeof line, swhy, NULL, NULL);
        }
        /* Failure lines get no daylight fields; the tick still counted as zero. */
        if (day->enabled && rc == CAM_OK)
            log_append_daylight(line, sizeof line, dt.now, g_day.today_s, day->light_tenths);
        if (dt.summary) {
            char sum[LOG_LINE_MAX];
            log_format_day_summary(sum, sizeof sum, now, dt.summary_s, day->light_tenths,
                                   dt.summary_met);
            if (emit(m, sum) != 0)
                return MONITOR_E_IO;
        }
        if (emit(m, line) != 0)
            return MONITOR_E_IO;

        if (rc == CAM_E_ABORTED)
            break;
        if (rc != CAM_OK && ++failures >= MONITOR_MAX_CAMERA_FAILURES) {
            fprintf(stderr, "ERROR: %d captures failed in a row; giving up.\n", failures);
            return MONITOR_E_CAMERA;
        }
        wait_interval(cfg->interval_s);
    }

    int signo = sig_pending();
    sig_clear();
    return signo == SIGTERM ? MONITOR_TERMINATE : MONITOR_STOPPED;
}
