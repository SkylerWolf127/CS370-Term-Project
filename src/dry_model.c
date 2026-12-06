#include "dry_model.h"

#include <stdio.h>

#include "soil_i2c.h"

void dry_state_init(struct dry_state *st)
{
    *st = (struct dry_state){ .prev_light = DRY_END_UNKNOWN };
}

/* x / 2 rounded half up (toward +infinity on a .5), for either sign. */
static int64_t halve(int64_t x)
{
    return x / 2 + (x % 2 > 0 ? 1 : 0);
}

int dry_bucket_add(struct dry_bucket *b, int64_t drop, int64_t dt)
{
    int64_t d, s;
    if (__builtin_add_overflow(b->sum_drop, drop, &d)
        || __builtin_add_overflow(b->sum_s, dt, &s))
        return -1;
    /* Forgetting: halving keeps the rate but lets new data count double,
     * so the model follows a plant that grows or a season that changes. */
    if (s > RATE_WINDOW_S) {
        d = halve(d);
        s = halve(s);
    }
    b->sum_drop = d;
    b->sum_s = s;
    return 0;
}

/* round(num / den) half up, for num >= 0 and den > 0. */
static bool div_round(int64_t num, int64_t den, int64_t *out)
{
    int64_t n;
    if (__builtin_add_overflow(num, den / 2, &n))
        return false;
    *out = n / den;
    return true;
}

bool dry_rate(const struct dry_bucket *b, fixed4_t *rate)
{
    if (b->sum_s < MIN_OBS_S)
        return false;
    if (b->sum_drop <= 0) {  /* net wetter or flat: not drying */
        *rate = 0;
        return true;
    }
    int64_t num, r;
    if (__builtin_mul_overflow(b->sum_drop, (int64_t)3600, &num)
        || !div_round(num, b->sum_s, &r))
        return false;
    *rate = r;
    return true;
}

static enum dry_end end_of(const struct dry_input *in)
{
    if (!in->light_ok)
        return DRY_END_UNKNOWN;
    return in->light == FUSION_LIGHT_BRIGHT ? DRY_END_BRIGHT : DRY_END_OTHER;
}

static bool daytime(const struct daylight_config *day, int minutes)
{
    return day && day->enabled && is_daytime(minutes, day->sunrise_min, day->sunset_min);
}

void dry_interval(const struct dry_state *st, const struct dry_input *in,
                  struct dry_interval *out)
{
    *out = (struct dry_interval){ .kind = DRY_IV_NONE, .cls = DRY_OTHER };
    if (!in->soil_ok || !st->have_prev)
        return;
    int64_t dt = in->now - st->prev_t;
    /* Outage, restart, or a clock step: the gap says nothing reliable. */
    if (dt <= 0 || dt > (int64_t)MAX_GAP_FACTOR * in->interval_s)
        return;
    out->dt = dt;

    /*
     * Watering: a big rise in one interval. Checked before the light ends,
     * because it needs only the soil probe. Pulling the probe out and
     * pushing it back in, or bumping it, can look exactly like watering.
     */
    fixed4_t rise = in->moisture - st->prev_moisture;
    if (rise >= WATER_EVENT_RISE) {
        out->kind = DRY_IV_WATERING;
        out->rise = rise;
        return;
    }
    if (in->now < st->settle_until) {
        out->kind = DRY_IV_SETTLE;  /* water still draining through: not evaporation */
        return;
    }

    /* Only intervals lit the same way at both ends; a failed camera at
     * either end is unknown light, so skipped too. */
    enum dry_end a = st->prev_light, b = end_of(in);
    if (a == DRY_END_UNKNOWN || a != b) {
        out->kind = DRY_IV_SKIP;
        return;
    }
    out->kind = DRY_IV_LEARN;
    out->cls = a == DRY_END_BRIGHT ? DRY_BRIGHT : DRY_OTHER;
    /* Keep slightly negative drops (noise): they cancel the positive noise. */
    out->drop = st->prev_moisture - in->moisture;
}

/* The interval prev -> now, if it may be learned from. */
static void learn(struct dry_state *st, const struct dry_input *in, struct dry_result *out)
{
    struct dry_interval iv;
    dry_interval(st, in, &iv);
    if (iv.kind == DRY_IV_WATERING) {
        st->settle_until = in->now + SETTLE_S;
        out->watering = true;
        out->rise = iv.rise;
        /* and the buckets are NOT reset: the pot dries as before */
    } else if (iv.kind == DRY_IV_LEARN) {
        dry_bucket_add(&st->bucket[iv.cls], iv.drop, iv.dt);
    }
}

void dry_update(struct dry_state *st, const struct dry_input *in, struct dry_result *out)
{
    out->watering = false;
    out->rise = 0;

    /* Daylight seen today, the denominator of p. Resets exactly where
     * daylight_step resets light_today: the first daytime tick of a date. */
    if (daytime(in->day, in->local.minutes)) {
        if (in->local.date != st->seen_date) {
            st->seen_today_s = 0;
            st->seen_date = in->local.date;
        }
        if (in->light_ok)
            st->seen_today_s += in->interval_s;
    }

    if (!in->soil_ok) {
        st->have_prev = false;  /* the next interval would bridge a failure */
        return;
    }
    if (st->have_prev)
        learn(st, in, out);
    st->have_prev = true;
    st->prev_moisture = in->moisture;
    st->prev_t = in->now;
    st->prev_light = end_of(in);
}

void dry_eta(const struct dry_state *st, const struct dry_eta_input *in, struct dry_eta *out)
{
    out->kind = DRY_ETA_NA;
    out->seconds = 0;
    if (!in->day || !in->day->enabled || !in->soil_ok)
        return;

    /* Where the existing soil verdict flips to NEEDS WATER. */
    fixed4_t remaining = in->moisture - (in->optimal_soil - SOIL_I2C_DEADBAND);
    if (remaining <= 0) {
        out->kind = DRY_ETA_NOW;
        return;
    }
    fixed4_t rb, ro;
    if (!dry_rate(&st->bucket[DRY_BRIGHT], &rb) || !dry_rate(&st->bucket[DRY_OTHER], &ro)) {
        out->kind = DRY_ETA_LEARNING;
        return;
    }
    if (rb == 0 && ro == 0) {
        out->kind = DRY_ETA_NONE;
        return;
    }

    /* p: the share of today's daylight that was bright, in 0.0001. Too
     * little seen yet: assume all bright, which gives the earliest ETA. */
    int64_t p = FIXED4_SCALE;
    if (st->seen_today_s >= P_MIN_SEEN_S) {
        int64_t num;
        if (__builtin_mul_overflow(in->light_today_s, FIXED4_SCALE, &num)
            || !div_round(num < 0 ? 0 : num, st->seen_today_s, &p) || p > FIXED4_SCALE)
            p = FIXED4_SCALE;
    }

    /* Rates scaled by 10000 (so p * rate stays exact), times step seconds,
     * compared against remaining in the same units: no rounding until the
     * answer, which is the end of the first step that reaches it. */
    int64_t day_rate, dim_part, night_rate, target, cum = 0;
    if (__builtin_mul_overflow(p, rb, &day_rate)
        || __builtin_mul_overflow(FIXED4_SCALE - p, ro, &dim_part)
        || __builtin_add_overflow(day_rate, dim_part, &day_rate)
        || __builtin_mul_overflow(ro, FIXED4_SCALE, &night_rate)
        || __builtin_mul_overflow(remaining, FIXED4_SCALE * 3600, &target)) {
        out->kind = DRY_ETA_OVER;
        return;
    }
    for (int64_t t = 0; t < ETA_MAX_S; t += ETA_STEP_S) {
        int minute = (int)((in->minutes + t / 60) % DAY_MINUTES);
        bool day = is_daytime(minute, in->day->sunrise_min, in->day->sunset_min);
        int64_t step;
        if (__builtin_mul_overflow(day ? day_rate : night_rate, (int64_t)ETA_STEP_S, &step)
            || __builtin_add_overflow(cum, step, &cum))
            break;
        if (cum >= target) {
            out->kind = DRY_ETA_AT;
            out->seconds = t + ETA_STEP_S;
            return;
        }
    }
    out->kind = DRY_ETA_OVER;
}

char *dry_eta_format(const struct dry_eta *e, char *buf, size_t len)
{
    switch (e->kind) {
    case DRY_ETA_NA:       snprintf(buf, len, "n/a"); break;
    case DRY_ETA_NOW:      snprintf(buf, len, "now"); break;
    case DRY_ETA_LEARNING: snprintf(buf, len, "learning"); break;
    case DRY_ETA_NONE:     snprintf(buf, len, "none"); break;
    case DRY_ETA_OVER:     snprintf(buf, len, ">7d"); break;
    case DRY_ETA_AT:
        snprintf(buf, len, "%lldh%02lldm", (long long)(e->seconds / 3600),
                 (long long)(e->seconds % 3600 / 60));
        break;
    }
    return buf;
}
