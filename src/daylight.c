#include "daylight.h"

#include <ctype.h>
#include <stdio.h>

#define SECONDS_PER_TENTH_HOUR 360

void daylight_defaults(struct daylight_config *d)
{
    d->enabled = false;
    d->sunrise_min = 0;
    d->sunset_min = 0;
    d->light_tenths = LIGHT_HOURS_DEFAULT_TENTHS;
}

static const char *skip_space(const char *s)
{
    while (isspace((unsigned char)*s))
        s++;
    return s;
}

int daylight_parse_hhmm(const char *s, int *minutes)
{
    if (!s || !minutes)
        return -1;
    s = skip_space(s);
    for (int i = 0; i < 5; i++) {
        if (i == 2 ? s[i] != ':' : !isdigit((unsigned char)s[i]))
            return -1;
    }
    int h = (s[0] - '0') * 10 + (s[1] - '0');
    int m = (s[3] - '0') * 10 + (s[4] - '0');
    if (*skip_space(s + 5) != '\0' || h > 23 || m > 59)
        return -1;
    *minutes = h * 60 + m;
    return 0;
}

int daylight_parse_hours(const char *s, int32_t *tenths)
{
    if (!s || !tenths)
        return -1;
    s = skip_space(s);
    if (!isdigit((unsigned char)*s))
        return -1;
    int32_t v = 0;
    for (; isdigit((unsigned char)*s); s++) {
        v = v * 10 + (*s - '0');
        if (v > LIGHT_HOURS_MAX_TENTHS)  /* whole hours; checked again below */
            return -1;
    }
    v *= 10;
    if (*s == '.') {
        s++;
        if (!isdigit((unsigned char)*s))
            return -1;
        v += *s++ - '0';
    }
    if (*skip_space(s) != '\0' || v < LIGHT_HOURS_MIN_TENTHS || v > LIGHT_HOURS_MAX_TENTHS)
        return -1;
    *tenths = v;
    return 0;
}

char *daylight_format_hhmm(int minutes, char *buf, size_t len)
{
    snprintf(buf, len, "%02d:%02d", minutes / 60, minutes % 60);
    return buf;
}

char *daylight_format_tenths(int32_t tenths, char *buf, size_t len)
{
    snprintf(buf, len, "%d.%d", (int)(tenths / 10), (int)(tenths % 10));
    return buf;
}

int32_t daylight_seconds_to_tenths(int64_t s)
{
    return s <= 0 ? 0 : (int32_t)(s / SECONDS_PER_TENTH_HOUR);
}

bool daylight_is_bright(fixed4_t level, fixed4_t optimal)
{
    return level >= optimal - LIGHT_BAND;
}

bool is_daytime(int now_minutes, int sunrise, int sunset)
{
    return now_minutes >= sunrise && now_minutes < sunset;
}

/*
 * "Too much light" is deliberately not judged here: the goal is a minimum
 * number of good-light hours, and the camera cannot tell harsh direct sun
 * from bright shade once it saturates.
 */
enum daylight_verdict daylight_verdict(int64_t today_s, int32_t goal_tenths,
                                       int now_minutes, int sunset)
{
    int64_t goal_s = (int64_t)goal_tenths * SECONDS_PER_TENTH_HOUR;
    if (today_s >= goal_s)
        return DAYLIGHT_V_MET;
    int64_t remaining_s = (int64_t)(sunset - now_minutes) * 60;
    if (remaining_s < goal_s - today_s)
        return DAYLIGHT_V_MORE;
    return DAYLIGHT_V_OK;
}

const char *daylight_verdict_str(enum daylight_verdict v)
{
    switch (v) {
    case DAYLIGHT_V_NIGHT: return "NIGHT";
    case DAYLIGHT_V_MET:   return "LIGHT GOAL MET";
    case DAYLIGHT_V_MORE:  return "NEEDS MORE LIGHT";
    case DAYLIGHT_V_OK:    return "LIGHT OK";
    }
    return "?";
}

const char *daylight_now_str(enum daylight_now n)
{
    switch (n) {
    case DAYLIGHT_NIGHT:  return "NIGHT";
    case DAYLIGHT_BRIGHT: return "BRIGHT";
    case DAYLIGHT_DIM:    return "DIM";
    case DAYLIGHT_FAILED: return "FAILED";
    }
    return "?";
}

void daylight_state_init(struct daylight_state *st)
{
    st->today_s = 0;
    st->date = 0;
    st->had_day_tick = false;
    st->summary_done = false;
}

static void close_day(struct daylight_state *st, const struct daylight_config *cfg,
                      struct daylight_tick *out)
{
    out->summary = true;
    out->summary_s = st->today_s;
    out->summary_met = st->today_s >= (int64_t)cfg->light_tenths * SECONDS_PER_TENTH_HOUR;
    st->summary_done = true;
}

int daylight_step(struct daylight_state *st, const struct daylight_config *cfg,
                  struct light_stats *stats, fixed4_t optimal, int interval_s,
                  struct daylight_clock now, bool captured, fixed4_t level,
                  struct daylight_tick *out)
{
    out->summary = false;
    out->summary_s = 0;
    out->summary_met = false;
    bool day = is_daytime(now.minutes, cfg->sunrise_min, cfg->sunset_min);

    if (!day) {
        out->now = DAYLIGHT_NIGHT;
        out->verdict = DAYLIGHT_V_NIGHT;
        /* First tick at/after sunset (or on a later date) closes the day. */
        if (st->had_day_tick && !st->summary_done
            && (now.date != st->date || now.minutes >= cfg->sunset_min))
            close_day(st, cfg, out);
        return 0;
    }

    if (now.date != st->date) {
        /* Ticks so sparse that no night tick closed yesterday: close it now. */
        if (st->had_day_tick && !st->summary_done)
            close_day(st, cfg, out);
        st->today_s = 0;
        st->date = now.date;
        st->had_day_tick = false;
        st->summary_done = false;
    }
    st->had_day_tick = true;

    int rc = 0;
    if (captured && light_stats_add(stats, level) != 0) {
        captured = false;
        rc = -1;
    }
    if (!captured) {
        out->now = DAYLIGHT_FAILED;  /* a missed tick counts as zero light */
    } else if (daylight_is_bright(level, optimal)) {
        out->now = DAYLIGHT_BRIGHT;
        st->today_s += interval_s;
    } else {
        out->now = DAYLIGHT_DIM;
    }
    out->verdict = daylight_verdict(st->today_s, cfg->light_tenths, now.minutes,
                                    cfg->sunset_min);
    return rc;
}

int baseline_capture(baseline_capture_fn capture, int timeout_ms,
                     const volatile sig_atomic_t *abort_flag, int aborted_status,
                     fixed4_t *out, char *why, size_t why_len)
{
    int64_t sum = 0;
    for (int i = 0; i < BASELINE_FRAMES; i++) {
        if (abort_flag && *abort_flag) {
            snprintf(why, why_len, "interrupted");
            return aborted_status;
        }
        fixed4_t level;
        int rc = capture(&level, timeout_ms, abort_flag, why, why_len);
        if (rc != 0)
            return rc;
        if (level < 0 || level > LIGHT_LEVEL_MAX) {
            snprintf(why, why_len, "frame %d out of range", i + 1);
            return -1;
        }
        sum += level;
    }
    /* Mean rounded half up, once: (2*sum + n) / (2n). */
    *out = (2 * sum + BASELINE_FRAMES) / (2 * BASELINE_FRAMES);
    return 0;
}

int baseline_warning(fixed4_t level)
{
    if (level >= BASELINE_SATURATED)
        return 1;
    if (level <= BASELINE_DARK)
        return -1;
    return 0;
}
