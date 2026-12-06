#define _POSIX_C_SOURCE 200809L

#include "log.h"

#include <dirent.h>
#include <errno.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "durable.h"

#define SESSION_PREFIX "session_"
#define SESSION_SUFFIX ".txt"
#define SESSION_STAMP_LEN 15  /* YYYYMMDD_HHMMSS */

/*
 * Session log durability: fflush protects against a process crash (the
 * bytes reach the kernel, which writes them out even if we die); fsync is
 * what protects against power loss (the bytes reach the SD card).
 */
static log_sync_fn g_sync = fsync;

void log_set_sync(log_sync_fn fn)
{
    g_sync = fn ? fn : fsync;
}

static void iso_time(char *buf, size_t len, time_t when)
{
    struct tm tm;
    if (!localtime_r(&when, &tm) || strftime(buf, len, "%Y-%m-%dT%H:%M:%S", &tm) == 0)
        snprintf(buf, len, "time=%lld", (long long)when);
}

int log_open(struct session_log *log, const char *dir, time_t started)
{
    log->fp = NULL;
    if (mkdir(dir, 0755) != 0 && errno != EEXIST)
        return -1;

    struct tm tm;
    char stamp[32];
    if (!localtime_r(&started, &tm) || strftime(stamp, sizeof stamp, "%Y%m%d_%H%M%S", &tm) == 0) {
        errno = EINVAL;
        return -1;
    }
    if (snprintf(log->path, sizeof log->path, "%s/" SESSION_PREFIX "%s" SESSION_SUFFIX,
                 dir, stamp) >= (int)sizeof log->path) {
        errno = ENAMETOOLONG;
        return -1;
    }
    log->fp = fopen(log->path, "a");
    if (!log->fp)
        return -1;
    /* Make the new file's directory entry itself survive a power cut. */
    if (durable_fsync_dir(dir) != 0)
        fprintf(stderr, "WARNING: fsync %s/ failed: %s\n", dir, strerror(errno));
    return 0;
}

int log_close(struct session_log *log)
{
    if (!log->fp)
        return 0;
    int rc = fclose(log->fp);
    log->fp = NULL;
    return rc == 0 ? 0 : -1;
}

void log_format_reading(char *buf, size_t len, time_t when, fixed4_t level,
                        fixed4_t avg, enum light_verdict v)
{
    log_format_reading_str(buf, len, when, level, &avg, light_verdict_str(v));
}

void log_format_reading_str(char *buf, size_t len, time_t when, fixed4_t level,
                            const fixed4_t *avg, const char *verdict)
{
    char ts[32], lv[FIXED4_STR_LEN], av[FIXED4_STR_LEN] = "NA";
    iso_time(ts, sizeof ts, when);
    if (avg)
        fixed4_format(*avg, av, sizeof av);
    snprintf(buf, len, "%s level=%s avg=%s %s", ts,
             fixed4_format(level, lv, sizeof lv), av, verdict);
}

void log_append_daylight(char *buf, size_t len, enum daylight_now now,
                         int64_t today_s, int32_t goal_tenths)
{
    size_t used = strnlen(buf, len);
    if (used >= len)
        return;
    char t[16], g[16];
    snprintf(buf + used, len - used, " now=%s light_today=%sh/%sh", daylight_now_str(now),
             daylight_format_tenths(daylight_seconds_to_tenths(today_s), t, sizeof t),
             daylight_format_tenths(goal_tenths, g, sizeof g));
}

void log_append_plant(char *buf, size_t len, const char *status)
{
    size_t used = strnlen(buf, len);
    if (used < len)
        snprintf(buf + used, len - used, " plant=%s", status);
}

void log_append_drying(char *buf, size_t len, const char *eta, const fixed4_t *bright,
                       const fixed4_t *other)
{
    size_t used = strnlen(buf, len);
    if (used >= len)
        return;
    bool nl = used > 0 && buf[used - 1] == '\n';
    char b[FIXED4_STR_LEN] = "NA", o[FIXED4_STR_LEN] = "NA", suffix[128];
    if (bright)
        fixed4_format(*bright, b, sizeof b);
    if (other)
        fixed4_format(*other, o, sizeof o);
    int n = snprintf(suffix, sizeof suffix, " eta=%s dry_bright=%s%%/h dry_other=%s%%/h%s",
                     eta, b, o, nl ? "\n" : "");
    size_t at = used - (nl ? 1 : 0);
    if (n < 0 || (size_t)n >= len - at)
        return;
    memcpy(buf + at, suffix, (size_t)n + 1);
}

void log_format_day_summary(char *buf, size_t len, time_t when, int64_t total_s,
                            int32_t goal_tenths, bool met)
{
    char ts[32], t[16], g[16];
    iso_time(ts, sizeof ts, when);
    snprintf(buf, len, "%s DAY SUMMARY light=%sh/%sh %s", ts,
             daylight_format_tenths(daylight_seconds_to_tenths(total_s), t, sizeof t),
             daylight_format_tenths(goal_tenths, g, sizeof g),
             met ? "GOAL MET" : "NEEDS MORE LIGHT");
}

void log_format_clock(char *buf, size_t len, time_t when)
{
    char ts[32], local[64];
    struct tm tm;
    iso_time(ts, sizeof ts, when);
    if (!localtime_r(&when, &tm)
        || strftime(local, sizeof local, "local=%Y-%m-%d %H:%M:%S utc_offset=%z", &tm) == 0)
        snprintf(local, sizeof local, "local=unknown");
    snprintf(buf, len, "%s CLOCK %s (day/night mode trusts this clock)", ts, local);
}

void log_format_event_lost(char *buf, size_t len, time_t when, const char *sensor,
                           int ticks, const char *reason)
{
    char ts[32];
    iso_time(ts, sizeof ts, when);
    snprintf(buf, len, "%s EVENT sensor=%s state=LOST ticks=%d reason=%s", ts, sensor,
             ticks, reason);
}

void log_format_event_recovered(char *buf, size_t len, time_t when, const char *sensor,
                                int64_t down_for)
{
    char ts[32];
    iso_time(ts, sizeof ts, when);
    snprintf(buf, len, "%s EVENT sensor=%s state=RECOVERED down_for=%llds", ts, sensor,
             (long long)down_for);
}

void log_format_event_clock(char *buf, size_t len, time_t when, const char *what,
                            int64_t delta)
{
    char ts[32];
    iso_time(ts, sizeof ts, when);
    snprintf(buf, len, "%s EVENT clock=%s delta=%lld", ts, what, (long long)delta);
}

void log_format_recovery(char *buf, size_t len, time_t when, int64_t last_tick,
                         const char *session, int64_t gap, const char *light_today,
                         bool partial_last_line)
{
    char ts[32], lt[32];
    iso_time(ts, sizeof ts, when);
    iso_time(lt, sizeof lt, (time_t)last_tick);
    snprintf(buf, len, "%s RECOVERY previous run ended uncleanly last_tick=%s session=%s"
             " gap=%llds light_today=%s%s", ts, lt, session, (long long)gap, light_today,
             partial_last_line ? " partial_last_line=yes" : "");
}

void log_format_note(char *buf, size_t len, time_t when, const char *text)
{
    char ts[32];
    iso_time(ts, sizeof ts, when);
    snprintf(buf, len, "%s %s", ts, text);
}

void log_format_failure(char *buf, size_t len, time_t when, const char *reason)
{
    char ts[32];
    iso_time(ts, sizeof ts, when);
    snprintf(buf, len, "%s ERROR capture failed: %s", ts, reason);
}

void log_append_soil(char *buf, size_t len, int soil_rc, soil_state_t state)
{
    size_t used = strnlen(buf, len);
    if (used >= len)
        return;
    if (soil_rc != SOIL_OK)
        snprintf(buf + used, len - used, " soil=ERROR(%s)", soil_strerror(soil_rc));
    else
        snprintf(buf + used, len - used, " soil=%s raw=%d %s", soil_state_str(state),
                 soil_state_raw(state), soil_verdict_str(state));
}

void log_append_soil_i2c(char *buf, size_t len, const char *err,
                         const struct soil_i2c_reading *r, const char *verdict)
{
    size_t used = strnlen(buf, len);
    if (used >= len)
        return;
    if (err || !r) {
        snprintf(buf + used, len - used, " soil=ERROR(%s)", err ? err : "no reading");
        return;
    }
    char m[FIXED4_STR_LEN], t[16] = "NA";
    if (r->temp_ok) {
        int32_t mag = r->temp_x10 < 0 ? -r->temp_x10 : r->temp_x10;
        snprintf(t, sizeof t, "%s%d.%d", r->temp_x10 < 0 ? "-" : "",
                 (int)(mag / 10), (int)(mag % 10));
    }
    snprintf(buf + used, len - used, " soil=%s raw=%d temp=%s %s",
             fixed4_format(r->moisture, m, sizeof m), (int)r->raw, t,
             verdict ? verdict : "");
}

int log_write_line(struct session_log *log, const char *line)
{
    if (!log->fp) {
        errno = EBADF;
        return -1;
    }
    if (fputs(line, log->fp) == EOF || fputc('\n', log->fp) == EOF)
        return -1;
    /* fflush reaches the kernel; fsync reaches the SD card. A power cut
     * then loses at most the reading in flight. */
    if (fflush(log->fp) != 0)
        return -1;
    if (g_sync(fileno(log->fp)) != 0)
        return 1;  /* the line is written, just not known to be on disk */
    return 0;
}

static int is_session_name(const char *name)
{
    size_t pre = strlen(SESSION_PREFIX), suf = strlen(SESSION_SUFFIX);
    return strlen(name) == pre + SESSION_STAMP_LEN + suf
        && strncmp(name, SESSION_PREFIX, pre) == 0
        && strcmp(name + pre + SESSION_STAMP_LEN, SESSION_SUFFIX) == 0;
}

int log_find_newest(const char *dir, char *out, size_t len)
{
    DIR *d = opendir(dir);
    if (!d)
        return errno == ENOENT ? 1 : -1;

    /* Timestamps are zero-padded, so the largest name is the newest. */
    char best[64] = "";
    struct dirent *e;
    errno = 0;
    while ((e = readdir(d)) != NULL) {
        /* is_session_name pins the length, so this always fits in best. */
        if (is_session_name(e->d_name) && strcmp(e->d_name, best) > 0)
            memcpy(best, e->d_name, strlen(e->d_name) + 1);
    }
    int read_err = errno;
    closedir(d);
    if (read_err)
        return -1;
    if (best[0] == '\0')
        return 1;
    if (snprintf(out, len, "%s/%s", dir, best) >= (int)len)
        return -1;
    return 0;
}

int log_print_file(const char *path, FILE *out)
{
    FILE *f = fopen(path, "r");
    if (!f)
        return -1;
    char buf[4096];
    size_t n;
    int rc = 0;
    while ((n = fread(buf, 1, sizeof buf, f)) > 0) {
        if (fwrite(buf, 1, n, out) != n) {
            rc = -1;
            break;
        }
    }
    if (ferror(f))
        rc = -1;
    fclose(f);
    return rc;
}
