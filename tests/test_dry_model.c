/*
 * The drying model (Phase B): light-dependent drying rates and the ETA to
 * NEEDS WATER. Pure logic with a fake clock, the state file, then the real
 * monitor loop with the model attached.
 */
#define _POSIX_C_SOURCE 200809L

#include "camera.h"
#include "dry_model.h"
#include "log.h"
#include "monitor.h"
#include "sig.h"
#include "soil_i2c.h"
#include "state.h"
#include "test.h"

#include <fcntl.h>
#include <signal.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>

#define WORK "build/tests/dry_model_tmp"
#define NOON ((int64_t)1796212800)  /* 2026-12-02T12:00:00 UTC, a whole hour */
#define IVL 60

static const struct daylight_config DAY_OFF = { false, 0, 0, 60 };
static const struct daylight_config DAY = { true, 7 * 60, 17 * 60, 60 };

/* ---- helpers ----------------------------------------------------------- */

static struct dry_input tick(int64_t t, enum fusion_light light, fixed4_t m)
{
    return (struct dry_input){ .now = t, .local = { 20261202, 12 * 60 }, .day = &DAY_OFF,
                               .interval_s = IVL, .light_ok = true, .light = light,
                               .soil_ok = true, .moisture = m };
}

/* One tick; returns whether it was a watering event. */
static bool step(struct dry_state *st, struct dry_input in)
{
    struct dry_result r;
    dry_update(st, &in, &r);
    return r.watering;
}

/* `n` intervals of IVL seconds: ticks at t0 .. t0 + n*IVL, moisture
 * m0 - k*drop. Returns how many watering events fired. */
static int feed(struct dry_state *st, int64_t t0, int n, fixed4_t m0, fixed4_t drop,
                enum fusion_light light)
{
    int w = 0;
    for (int k = 0; k <= n; k++)
        w += step(st, tick(t0 + (int64_t)k * IVL, light, m0 - k * drop));
    return w;
}

static fixed4_t rate_of(const struct dry_state *st, enum dry_class c)
{
    fixed4_t r = -1;
    CHECK(dry_rate(&st->bucket[c], &r));
    return r;
}

/* ---- rates ------------------------------------------------------------- */

static void test_constant_slopes(void)
{
    struct dry_state st;
    dry_state_init(&st);
    /* Bright: 0.0100 points per minute = 0.6000 %/h, for one hour. */
    CHECK_EQ(feed(&st, NOON, 60, 600000, 100, FUSION_LIGHT_BRIGHT), 0);
    CHECK_EQ(st.bucket[DRY_BRIGHT].sum_s, 3600);
    CHECK_EQ(st.bucket[DRY_BRIGHT].sum_drop, 6000);
    CHECK_EQ(rate_of(&st, DRY_BRIGHT), 6000);
    CHECK_EQ(st.bucket[DRY_OTHER].sum_s, 0);

    /* Then dim: 0.0030 per minute = 0.1800 %/h. The first interval has a
     * bright end and a dim end: mixed, skipped. */
    int64_t t1 = NOON + 3600 + IVL;
    CHECK_EQ(feed(&st, t1, 60, 590000, 30, FUSION_LIGHT_DIM), 0);
    CHECK_EQ(st.bucket[DRY_OTHER].sum_s, 3600);
    CHECK_EQ(st.bucket[DRY_OTHER].sum_drop, 1800);
    CHECK_EQ(rate_of(&st, DRY_OTHER), 1800);
    CHECK_EQ(st.bucket[DRY_BRIGHT].sum_s, 3600);  /* untouched */

    /* NIGHT goes to the same OTHER bucket as DIM. */
    struct dry_state n;
    dry_state_init(&n);
    feed(&n, NOON, 60, 600000, 30, FUSION_LIGHT_NIGHT);
    CHECK_EQ(rate_of(&n, DRY_OTHER), 1800);

    /* Not valid before MIN_OBS_S. */
    struct dry_state s;
    dry_state_init(&s);
    feed(&s, NOON, 59, 600000, 100, FUSION_LIGHT_BRIGHT);
    fixed4_t r = 77;
    CHECK(!dry_rate(&s.bucket[DRY_BRIGHT], &r));
    CHECK_EQ(r, 77);

    /* Rounding happens once: 1 point over 7 intervals of 60 s. */
    struct dry_bucket b = { 1, 3600 };
    CHECK(dry_rate(&b, &r));
    CHECK_EQ(r, 1);
    b = (struct dry_bucket){ 1, 7200 };  /* 0.5 -> rounds half up to 1 */
    CHECK(dry_rate(&b, &r));
    CHECK_EQ(r, 1);
    b = (struct dry_bucket){ 1, 7201 };
    CHECK(dry_rate(&b, &r));
    CHECK_EQ(r, 0);
    b = (struct dry_bucket){ -500, 7200 };  /* getting wetter: clamped */
    CHECK(dry_rate(&b, &r));
    CHECK_EQ(r, 0);
    b = (struct dry_bucket){ INT64_MAX / 2, 3600 };  /* overflow: not valid */
    CHECK(!dry_rate(&b, &r));
}

static void test_skips(void)
{
    struct dry_state st;
    dry_state_init(&st);
    /* Gaps: 3 x interval is the limit. */
    step(&st, tick(NOON, FUSION_LIGHT_BRIGHT, 500000));
    step(&st, tick(NOON + 3 * IVL, FUSION_LIGHT_BRIGHT, 499000));
    CHECK_EQ(st.bucket[DRY_BRIGHT].sum_s, 180);
    CHECK_EQ(st.bucket[DRY_BRIGHT].sum_drop, 1000);
    step(&st, tick(NOON + 6 * IVL + 1, FUSION_LIGHT_BRIGHT, 400000));  /* 181 s */
    CHECK_EQ(st.bucket[DRY_BRIGHT].sum_s, 180);
    /* Clock went backwards, or did not move. */
    step(&st, tick(NOON, FUSION_LIGHT_BRIGHT, 300000));
    step(&st, tick(NOON, FUSION_LIGHT_BRIGHT, 200000));
    CHECK_EQ(st.bucket[DRY_BRIGHT].sum_s, 180);

    /* A failed soil tick: neither interval around it is learned. */
    dry_state_init(&st);
    step(&st, tick(NOON, FUSION_LIGHT_BRIGHT, 500000));
    struct dry_input fail = tick(NOON + IVL, FUSION_LIGHT_BRIGHT, 0);
    fail.soil_ok = false;
    step(&st, fail);
    step(&st, tick(NOON + 2 * IVL, FUSION_LIGHT_BRIGHT, 499000));
    CHECK_EQ(st.bucket[DRY_BRIGHT].sum_s, 0);
    step(&st, tick(NOON + 3 * IVL, FUSION_LIGHT_BRIGHT, 498000));  /* both ends fine */
    CHECK_EQ(st.bucket[DRY_BRIGHT].sum_s, IVL);

    /* A failed camera at either end: unknown light, skipped. */
    dry_state_init(&st);
    step(&st, tick(NOON, FUSION_LIGHT_BRIGHT, 500000));
    struct dry_input dark = tick(NOON + IVL, FUSION_LIGHT_BRIGHT, 499000);
    dark.light_ok = false;
    step(&st, dark);
    step(&st, tick(NOON + 2 * IVL, FUSION_LIGHT_BRIGHT, 498000));
    CHECK_EQ(st.bucket[DRY_BRIGHT].sum_s, 0);
    CHECK_EQ(st.bucket[DRY_OTHER].sum_s, 0);

    /* Mixed ends either way round. */
    dry_state_init(&st);
    step(&st, tick(NOON, FUSION_LIGHT_BRIGHT, 500000));
    step(&st, tick(NOON + IVL, FUSION_LIGHT_DIM, 499000));
    step(&st, tick(NOON + 2 * IVL, FUSION_LIGHT_BRIGHT, 498000));
    CHECK_EQ(st.bucket[DRY_BRIGHT].sum_s + st.bucket[DRY_OTHER].sum_s, 0);
}

static void test_watering(void)
{
    struct dry_state st;
    dry_state_init(&st);
    feed(&st, NOON, 60, 400000, 100, FUSION_LIGHT_BRIGHT);  /* 1 h, ends at 39.4000 */
    struct dry_bucket before = st.bucket[DRY_BRIGHT];
    int64_t t = NOON + 3600;

    /* +12.3400 in one interval. */
    struct dry_result r;
    struct dry_input in = tick(t + IVL, FUSION_LIGHT_BRIGHT, 394000 + 123400);
    dry_update(&st, &in, &r);
    CHECK(r.watering);
    CHECK_EQ(r.rise, 123400);
    CHECK_EQ(st.settle_until, t + IVL + SETTLE_S);
    /* That interval is skipped, and the buckets are NOT reset. */
    CHECK_EQ(st.bucket[DRY_BRIGHT].sum_s, before.sum_s);
    CHECK_EQ(st.bucket[DRY_BRIGHT].sum_drop, before.sum_drop);

    /* The settle window (30 min of fast drainage, now < settle_until) is
     * excluded: ticks up to settle_until - IVL... */
    int events = feed(&st, t + IVL, SETTLE_S / IVL - 1, 517400, 2000, FUSION_LIGHT_BRIGHT);
    CHECK_EQ(events, 0);  /* ...and the event fired once */
    CHECK_EQ(st.bucket[DRY_BRIGHT].sum_s, before.sum_s);
    /* ...then learning resumes with the tick AT settle_until. */
    step(&st, tick(st.settle_until, FUSION_LIGHT_BRIGHT, 459300));
    CHECK_EQ(st.bucket[DRY_BRIGHT].sum_s, before.sum_s + IVL);
    CHECK_EQ(st.bucket[DRY_BRIGHT].sum_drop, before.sum_drop + 100);

    /* The threshold: exactly 8.0000 is watering, 7.9999 is not. */
    dry_state_init(&st);
    step(&st, tick(NOON, FUSION_LIGHT_DIM, 300000));
    CHECK(!step(&st, tick(NOON + IVL, FUSION_LIGHT_DIM, 379999)));
    dry_state_init(&st);
    step(&st, tick(NOON, FUSION_LIGHT_DIM, 300000));
    CHECK(step(&st, tick(NOON + IVL, FUSION_LIGHT_DIM, 380000)));

    /* The 20% -> 50% jump. */
    dry_state_init(&st);
    step(&st, tick(NOON, FUSION_LIGHT_BRIGHT, 200000));
    in = tick(NOON + IVL, FUSION_LIGHT_BRIGHT, 500000);
    dry_update(&st, &in, &r);
    CHECK(r.watering);
    CHECK_EQ(r.rise, 300000);
    CHECK_EQ(st.bucket[DRY_BRIGHT].sum_s, 0);
}

static void test_noise(void)
{
    struct dry_state st;
    dry_state_init(&st);
    /* +/-0.0010 around 50 for two hours: an even number of intervals. */
    int events = 0;
    for (int k = 0; k <= 120; k++)
        events += step(&st, tick(NOON + (int64_t)k * IVL, FUSION_LIGHT_DIM,
                                 k % 2 ? 500010 : 499990));
    CHECK_EQ(events, 0);
    CHECK_EQ(st.bucket[DRY_OTHER].sum_s, 7200);
    CHECK_EQ(st.bucket[DRY_OTHER].sum_drop, 0);  /* negatives kept, so it cancels */
    CHECK_EQ(rate_of(&st, DRY_OTHER), 0);
}

static void test_forgetting(void)
{
    /* 1.0000 %/h for exactly 7 days, then one more 360 s interval at the
     * same rate (drop 0.1000) pushes it over the limit. */
    struct dry_bucket b = { 1680000, RATE_WINDOW_S };
    fixed4_t r;
    CHECK(dry_rate(&b, &r));
    CHECK_EQ(r, 10000);
    CHECK_EQ(dry_bucket_add(&b, 1000, 360), 0);
    CHECK_EQ(b.sum_s, 302580);     /* 605160 / 2 */
    CHECK_EQ(b.sum_drop, 840500);  /* 1681000 / 2 */
    CHECK(dry_rate(&b, &r));
    CHECK_EQ(r, 10000);            /* same rate */

    /* At the limit exactly: no halving. */
    b = (struct dry_bucket){ 0, RATE_WINDOW_S - 60 };
    dry_bucket_add(&b, 10, 60);
    CHECK_EQ(b.sum_s, RATE_WINDOW_S);

    /* Round half up, both signs. */
    b = (struct dry_bucket){ 2, RATE_WINDOW_S };
    dry_bucket_add(&b, 1, 1);      /* 3 / 2 = 1.5 -> 2; 604801 / 2 -> 302401 */
    CHECK_EQ(b.sum_drop, 2);
    CHECK_EQ(b.sum_s, 302401);
    b = (struct dry_bucket){ -2, RATE_WINDOW_S };
    dry_bucket_add(&b, -1, 1);     /* -3 / 2 = -1.5 -> -1 */
    CHECK_EQ(b.sum_drop, -1);

    /* Overflow: refused, untouched. */
    b = (struct dry_bucket){ INT64_MAX, 10 };
    CHECK_EQ(dry_bucket_add(&b, 1, 1), -1);
    CHECK_EQ(b.sum_s, 10);
}

/* ---- ETA --------------------------------------------------------------- */

/* Buckets with exact rates: `rate` in 0.0001 %/h over 10 hours. */
static void set_rates(struct dry_state *st, fixed4_t bright, fixed4_t other)
{
    dry_state_init(st);
    st->bucket[DRY_BRIGHT] = (struct dry_bucket){ bright * 10, 36000 };
    st->bucket[DRY_OTHER] = (struct dry_bucket){ other * 10, 36000 };
}

static struct dry_eta eta_of(const struct dry_state *st, int minutes, fixed4_t moisture,
                             int64_t light_today_s)
{
    struct dry_eta_input in = { .day = &DAY, .minutes = minutes, .soil_ok = true,
                                .moisture = moisture, .optimal_soil = 500000,
                                .light_today_s = light_today_s };
    struct dry_eta e;
    dry_eta(st, &in, &e);
    return e;
}

static void test_eta_cases(void)
{
    struct dry_state st;
    set_rates(&st, 20000, 5000);
    st.seen_today_s = 14400;
    char buf[24];

    /* Threshold = optimal 50 - band 5 = 45. At or below it: now. */
    CHECK_EQ(eta_of(&st, 900, 450000, 7200).kind, DRY_ETA_NOW);
    CHECK_EQ(eta_of(&st, 900, 100000, 7200).kind, DRY_ETA_NOW);

    /* n/a without sunrise/sunset, or without a moisture number. */
    struct dry_eta_input in = { .day = &DAY_OFF, .minutes = 900, .soil_ok = true,
                                .moisture = 800000, .optimal_soil = 500000 };
    struct dry_eta e;
    dry_eta(&st, &in, &e);
    CHECK_EQ(e.kind, DRY_ETA_NA);
    CHECK_STR(dry_eta_format(&e, buf, sizeof buf), "n/a");
    in.day = &DAY;
    in.soil_ok = false;
    dry_eta(&st, &in, &e);
    CHECK_EQ(e.kind, DRY_ETA_NA);

    /* Learning until BOTH buckets have MIN_OBS_S. */
    struct dry_state l = st;
    l.bucket[DRY_BRIGHT].sum_s = MIN_OBS_S - 1;
    CHECK_EQ(eta_of(&l, 900, 800000, 7200).kind, DRY_ETA_LEARNING);
    l = st;
    l.bucket[DRY_OTHER].sum_s = MIN_OBS_S - 1;
    e = eta_of(&l, 900, 800000, 7200);
    CHECK_EQ(e.kind, DRY_ETA_LEARNING);
    CHECK_STR(dry_eta_format(&e, buf, sizeof buf), "learning");

    /* Both rates zero: none. */
    struct dry_state z;
    set_rates(&z, 0, 0);
    e = eta_of(&z, 900, 800000, 7200);
    CHECK_EQ(e.kind, DRY_ETA_NONE);
    CHECK_STR(dry_eta_format(&e, buf, sizeof buf), "none");

    /* 0.0001 %/h for 15 points: 150000 h. */
    struct dry_state slow;
    set_rates(&slow, 1, 1);
    e = eta_of(&slow, 900, 600000, 7200);
    CHECK_EQ(e.kind, DRY_ETA_OVER);
    CHECK_STR(dry_eta_format(&e, buf, sizeof buf), ">7d");

    e = (struct dry_eta){ DRY_ETA_AT, 6 * 3600 + 20 * 60 };
    CHECK_STR(dry_eta_format(&e, buf, sizeof buf), "6h20m");
    e = (struct dry_eta){ DRY_ETA_NOW, 0 };
    CHECK_STR(dry_eta_format(&e, buf, sizeof buf), "now");
}

static void test_eta_hand_computed(void)
{
    /*
     * bright 2.0000 %/h, other 0.5000 %/h. p = 7200 / 14400 = 0.5, so a day
     * step dries at 0.5 * 2.0 + 0.5 * 0.5 = 1.25 %/h; night at 0.5 %/h.
     * Day 07:00-17:00. Now 15:00, moisture 75, threshold 45: 30 points.
     *
     *   15:00-17:00 day    2 h x 1.25 =  2.50   total  2.50
     *   17:00-07:00 night 14 h x 0.50 =  7.00   total  9.50
     *   07:00-17:00 day   10 h x 1.25 = 12.50   total 22.00
     *   17:00-07:00 night 14 h x 0.50 =  7.00   total 29.00
     *   07:00-     day   needs 1.00 more at 1.25 %/h = 48 min; in 10 min
     *                    steps of 0.2083 that is 4.8 -> the 5th step, 50 min
     *
     * 2 + 14 + 10 + 14 h + 50 min = 40h50m.
     */
    struct dry_state st;
    set_rates(&st, 20000, 5000);
    st.seen_today_s = 14400;
    struct dry_eta e = eta_of(&st, 15 * 60, 750000, 7200);
    CHECK_EQ(e.kind, DRY_ETA_AT);
    CHECK_EQ(e.seconds, 40 * 3600 + 50 * 60);
    char buf[24];
    CHECK_STR(dry_eta_format(&e, buf, sizeof buf), "40h50m");

    /* Starting at night: 22:00, 2 points. 9 h of night at 0.5 = 4.5 >= 2:
     * 2 / 0.5 = 4 h exactly. */
    e = eta_of(&st, 22 * 60, 470000, 7200);
    CHECK_EQ(e.seconds, 4 * 3600);
}

static void test_eta_p_fallback(void)
{
    /* Less than P_MIN_SEEN_S of daylight seen: p = 1 whatever light_today
     * says, which is the same as a day that was all bright. */
    struct dry_state st;
    set_rates(&st, 20000, 5000);
    st.seen_today_s = P_MIN_SEEN_S - 1;
    struct dry_eta fallback = eta_of(&st, 9 * 60, 600000, 0);
    st.seen_today_s = 7200;
    struct dry_eta all_bright = eta_of(&st, 9 * 60, 600000, 7200);
    CHECK_EQ(fallback.kind, DRY_ETA_AT);
    CHECK_EQ(fallback.seconds, all_bright.seconds);
    /* 15 points at 2.0 %/h in daytime: 7.5 h. */
    CHECK_EQ(all_bright.seconds, 7 * 3600 + 30 * 60);
}

/* Spec 3.1 for the forecast: the same moisture, a different ETA because of light. */
static void test_fusion_not_stapled_eta_bright_rate(void)
{
    struct dry_state slow, fast;
    set_rates(&slow, 10000, 5000);
    set_rates(&fast, 30000, 5000);
    slow.seen_today_s = fast.seen_today_s = 7200;
    struct dry_eta a = eta_of(&slow, 9 * 60, 600000, 7200);
    struct dry_eta b = eta_of(&fast, 9 * 60, 600000, 7200);
    CHECK_EQ(a.kind, DRY_ETA_AT);
    CHECK_EQ(b.kind, DRY_ETA_AT);
    CHECK(b.seconds < a.seconds);
}

static void test_fusion_not_stapled_eta_p(void)
{
    struct dry_state st;
    set_rates(&st, 30000, 5000);
    st.seen_today_s = 14400;
    struct dry_eta sunny = eta_of(&st, 9 * 60, 600000, 14400);  /* p = 1 */
    struct dry_eta cloudy = eta_of(&st, 9 * 60, 600000, 3600);  /* p = 0.25 */
    CHECK_EQ(sunny.kind, DRY_ETA_AT);
    CHECK_EQ(cloudy.kind, DRY_ETA_AT);
    CHECK(cloudy.seconds > sunny.seconds);
}

static void test_seen_today(void)
{
    struct dry_state st;
    dry_state_init(&st);
    struct dry_input in = tick(NOON, FUSION_LIGHT_BRIGHT, 500000);
    in.day = &DAY;
    step(&st, in);                                  /* bright day tick */
    in.light = FUSION_LIGHT_DIM;
    step(&st, in);                                  /* dim day tick */
    in.light_ok = false;
    step(&st, in);                                  /* failed: not seen */
    CHECK_EQ(st.seen_today_s, 2 * IVL);
    CHECK_EQ(st.seen_date, 20261202);
    in.light_ok = true;
    in.local = (struct daylight_clock){ 20261203, 2 * 60 };  /* after midnight, night */
    in.light = FUSION_LIGHT_NIGHT;
    step(&st, in);
    CHECK_EQ(st.seen_today_s, 2 * IVL);  /* resets with light_today: at sunrise */
    in.local = (struct daylight_clock){ 20261203, 7 * 60 };
    in.light = FUSION_LIGHT_DIM;
    step(&st, in);
    CHECK_EQ(st.seen_today_s, IVL);
    CHECK_EQ(st.seen_date, 20261203);
    in.day = &DAY_OFF;  /* day/night off: nothing counted */
    step(&st, in);
    CHECK_EQ(st.seen_today_s, IVL);
}

/* ---- persistence ------------------------------------------------------- */

#define STATE "state.txt"

static const struct run_state RUN = {
    .running = true, .last_tick = 1796229660, .session = "session_20261202_160000.txt",
    .light_date = 20261202, .light_today_s = 9000,
};

static struct dry_state sample(void)
{
    struct dry_state d;
    dry_state_init(&d);
    d.bucket[DRY_BRIGHT] = (struct dry_bucket){ 123456, 7200 };
    d.bucket[DRY_OTHER] = (struct dry_bucket){ -42, 3660 };
    d.have_prev = true;
    d.prev_moisture = 512345;
    d.prev_t = 1796229660;
    d.prev_light = DRY_END_OTHER;
    d.settle_until = 1796231000;
    d.seen_today_s = 18000;
    d.seen_date = 20261202;
    return d;
}

static bool same(const struct dry_state *a, const struct dry_state *b)
{
    return a->bucket[0].sum_drop == b->bucket[0].sum_drop
        && a->bucket[0].sum_s == b->bucket[0].sum_s
        && a->bucket[1].sum_drop == b->bucket[1].sum_drop
        && a->bucket[1].sum_s == b->bucket[1].sum_s && a->have_prev == b->have_prev
        && a->prev_moisture == b->prev_moisture && a->prev_t == b->prev_t
        && a->prev_light == b->prev_light && a->settle_until == b->settle_until
        && a->seen_today_s == b->seen_today_s && a->seen_date == b->seen_date;
}

static void write_file(const char *path, const char *buf, size_t n)
{
    FILE *f = fopen(path, "w");
    CHECK(f != NULL);
    if (f) {
        fwrite(buf, 1, n, f);
        fclose(f);
    }
}

static void test_persist(void)
{
    struct dry_state want = sample(), got, zero;
    dry_state_init(&zero);
    char why[160];

    unlink(STATE);
    got = want;
    CHECK(!state_load_dry(STATE, &got));  /* missing: from zero */
    CHECK(same(&got, &zero));

    CHECK_EQ(state_save_full(STATE, &RUN, &want), 0);
    CHECK(state_load_dry(STATE, &got));
    CHECK(same(&got, &want));
    struct run_state run;
    CHECK_EQ(state_load(STATE, &run, why, sizeof why), STATE_LOADED);
    CHECK_EQ(run.light_today_s, 9000);

    /* A file from before the model (or detached): from zero, still loads. */
    CHECK_EQ(state_save(STATE, &RUN), 0);
    got = want;
    CHECK(!state_load_dry(STATE, &got));
    CHECK(same(&got, &zero));

    /* Truncated at every length: never crashes; either the whole model or
     * nothing. And the run state is never LOADED from a cut file. */
    CHECK_EQ(state_save_full(STATE, &RUN, &want), 0);
    char full[1024];
    FILE *f = fopen(STATE, "r");
    size_t n = f ? fread(full, 1, sizeof full, f) : 0;
    if (f)
        fclose(f);
    CHECK(n > 200);
    for (size_t cut = 0; cut < n; cut++) {
        write_file(STATE, full, cut);
        bool ok = state_load_dry(STATE, &got);
        CHECK(same(&got, ok ? &want : &zero));
        CHECK_EQ(state_load(STATE, &run, why, sizeof why), STATE_CORRUPT);
    }

    static const char *const corrupt[] = {
        "dry_b_s=-1\n", "dry_b_s=604801\n", "dry_prev_light=3\n", "dry_prev_m=1000001\n",
        "dry_b_drop=--5\n", "dry_b_drop=\n", "dry_seen=86401\n", "dry_prev=2\n",
        "dry_settle=12x\n",
    };
    for (size_t i = 0; i < sizeof corrupt / sizeof corrupt[0]; i++) {
        char text[1200];
        /* A complete good file with one bad line appended. */
        memcpy(text, full, n);
        size_t k = strlen(corrupt[i]);
        memcpy(text + n, corrupt[i], k);
        write_file(STATE, text, n + k);
        got = want;
        CHECK(!state_load_dry(STATE, &got));
        CHECK(same(&got, &zero));
    }
    char junk[600];
    for (size_t i = 0; i < sizeof junk; i++)
        junk[i] = (char)(i * 37 + 11);
    write_file(STATE, junk, sizeof junk);
    CHECK(!state_load_dry(STATE, &got));
    CHECK(same(&got, &zero));
}

static void test_restart_gap(void)
{
    struct dry_state st, back;
    dry_state_init(&st);
    feed(&st, NOON, 60, 600000, 100, FUSION_LIGHT_BRIGHT);
    CHECK_EQ(state_save_full(STATE, &RUN, &st), 0);
    CHECK(state_load_dry(STATE, &back));
    CHECK(same(&back, &st));

    /* Down for 4 intervals: the bridging interval is skipped... */
    int64_t t = NOON + 3600 + 4 * IVL;
    step(&back, tick(t, FUSION_LIGHT_BRIGHT, 500000));
    CHECK_EQ(back.bucket[DRY_BRIGHT].sum_s, 3600);
    CHECK_EQ(back.bucket[DRY_BRIGHT].sum_drop, 6000);
    /* ...and learning resumes from the new reading. */
    step(&back, tick(t + IVL, FUSION_LIGHT_BRIGHT, 499900));
    CHECK_EQ(back.bucket[DRY_BRIGHT].sum_s, 3660);

    /* Back within the limit: bridged as one interval. */
    CHECK(state_load_dry(STATE, &back));
    step(&back, tick(NOON + 3600 + 3 * IVL, FUSION_LIGHT_BRIGHT, 594000 - 300));
    CHECK_EQ(back.bucket[DRY_BRIGHT].sum_s, 3780);
}

/* ---- the suffix formatter ---------------------------------------------- */

static void test_suffix_format(void)
{
    char line[LOG_LINE_MAX] = "2026-12-02T12:00:00 level=1.0000 plant=OK";
    fixed4_t b = 19000;
    log_append_drying(line, sizeof line, "6h20m", &b, NULL);
    CHECK_STR(line, "2026-12-02T12:00:00 level=1.0000 plant=OK eta=6h20m"
                    " dry_bright=1.9000%/h dry_other=NA%/h");

    /* Before a trailing newline. */
    char nl[LOG_LINE_MAX] = "x plant=STRESSED\n";
    fixed4_t o = 0;
    log_append_drying(nl, sizeof nl, "learning", NULL, &o);
    CHECK_STR(nl, "x plant=STRESSED eta=learning dry_bright=NA%/h dry_other=0.0000%/h\n");

    /* Does not fit: left exactly as it was. */
    char tiny[24] = "x plant=OK";
    log_append_drying(tiny, sizeof tiny, "now", NULL, NULL);
    CHECK_STR(tiny, "x plant=OK");
}

/* ---- the real monitor loop, model attached ------------------------------ */

static time_t g_now;
static int g_ticks, g_stop_after;
static const char *g_soil;  /* 'd' 20 %, 'o' 50 %, 'w' 80 % per tick */

static int fake_camera(fixed4_t *level, int timeout_ms,
                       const volatile sig_atomic_t *abort_flag, char *why, size_t why_len)
{
    (void)timeout_ms;
    (void)abort_flag;
    (void)why;
    (void)why_len;
    g_ticks++;
    *level = 600000;  /* bright */
    return CAM_OK;
}

static int fake_soil(bool *id_checked, int32_t dry, int32_t wet,
                     struct soil_i2c_reading *out, char *why, size_t why_len)
{
    (void)dry;
    (void)wet;
    (void)why;
    (void)why_len;
    size_t n = strlen(g_soil), i = (size_t)(g_ticks - 1);
    char c = g_soil[i < n ? i : n - 1];
    *id_checked = true;
    *out = (struct soil_i2c_reading){ .raw = 1100, .temp_x10 = 215, .temp_ok = true,
                                      .moisture = c == 'd' ? 200000 : c == 'w' ? 800000
                                                                                : 500000 };
    return SOIL_I2C_OK;
}

static time_t fake_now(void) { return g_now; }

static void fake_sleep(int s)
{
    g_now += s;
    if (g_ticks >= g_stop_after)
        raise(SIGTERM);
}

static const struct monitor_hooks HOOKS = { fake_camera, fake_soil, fake_now, fake_sleep,
                                            "tmpimg" };
static const struct config CFG = { IVL, 500000 };
static const struct soil_config SOIL = { SOIL_BACKEND_I2C, 200, 2000, 500000 };

static char g_buf[1 << 16];

static const char *run_log(int ticks, const char *soil, const struct daylight_config *day,
                           bool attach)
{
    CHECK_EQ(system("rm -rf logs state tmpimg && mkdir tmpimg"), 0);
    g_now = (time_t)NOON;
    g_ticks = 0;
    g_stop_after = ticks;
    g_soil = soil;
    static const struct fusion_config on = { true };
    struct monitor_state m;
    monitor_init(&m);
    monitor_set_fusion(&on);
    monitor_attach_dry_model(attach);
    CHECK_EQ(monitor_run(&m, &CFG, &SOIL, day), MONITOR_TERMINATE);
    CHECK_EQ(monitor_close(&m), 0);
    monitor_attach_dry_model(false);

    char path[LOG_PATH_MAX];
    g_buf[0] = '\0';
    CHECK_EQ(log_find_newest(LOG_DIR, path, sizeof path), 0);
    FILE *f = fopen(path, "r");
    size_t n = f ? fread(g_buf, 1, sizeof g_buf - 1, f) : 0;
    g_buf[n] = '\0';
    if (f)
        fclose(f);
    return g_buf;
}

static int count(const char *hay, const char *needle)
{
    int n = 0;
    for (const char *p = hay; (p = strstr(p, needle)) != NULL; p++)
        n++;
    return n;
}

static bool state_has_dry_keys(void)
{
    char buf[2048] = "";
    FILE *f = fopen(STATE_PATH, "r");
    if (f) {
        buf[fread(buf, 1, sizeof buf - 1, f)] = '\0';
        fclose(f);
    }
    return strstr(buf, "dry_b_s=") != NULL;
}

static void test_monitor_attached(void)
{
    /* Phase A's scenario, model attached: 20 % -> 50 % is a watering. */
    const char *log = run_log(6, "ddddoo", &DAY_OFF, true);
    CHECK_EQ(count(log, " NEEDS WATER plant=NEEDS WATER eta=n/a dry_bright=NA%/h"
                        " dry_other=NA%/h\n"), 2);
    CHECK_EQ(count(log, " NEEDS WATER plant=STRESSED eta=n/a dry_bright=NA%/h"
                        " dry_other=NA%/h\n"), 2);
    CHECK_EQ(count(log, " SOIL OK plant=OK eta=n/a dry_bright=NA%/h dry_other=NA%/h\n"), 2);
    CHECK_EQ(count(log, "EVENT watering detected"), 1);
    /* Plant EVENT first (Phase A's step), then the model's. */
    CHECK(strstr(log, "dry_other=NA%/h\n"
                      "2026-12-02T12:04:00 EVENT plant=OK was=STRESSED\n"
                      "2026-12-02T12:04:00 EVENT watering detected rise=30.0000\n") != NULL);
    CHECK_EQ(count(log, "\n"), 6 + 2 + 1);
    CHECK(state_has_dry_keys());

    /* Day/night on, nothing learned yet: learning. */
    log = run_log(2, "w", &DAY, true);
    CHECK_EQ(count(log, " plant=TOO WET eta=learning dry_bright=NA%/h dry_other=NA%/h"), 2);

    /* Detached: Phase A output exactly, and no dry_ keys saved. */
    log = run_log(6, "ddddoo", &DAY_OFF, false);
    CHECK_EQ(count(log, "eta="), 0);
    CHECK_EQ(count(log, "watering"), 0);
    CHECK_EQ(count(log, "\n"), 6 + 2);
    CHECK(!state_has_dry_keys());
}

int main(void)
{
    setenv("TZ", "UTC", 1);
    tzset();
    if (system("rm -rf " WORK " && mkdir -p " WORK) != 0 || chdir(WORK) != 0)
        return 1;
    if (sig_install() != 0)
        return 1;

    test_constant_slopes();
    test_skips();
    test_watering();
    test_noise();
    test_forgetting();
    test_eta_cases();
    test_eta_hand_computed();
    test_eta_p_fallback();
    test_fusion_not_stapled_eta_bright_rate();
    test_fusion_not_stapled_eta_p();
    test_seen_today();
    test_persist();
    test_restart_gap();
    test_suffix_format();

    fflush(stdout);
    int saved_out = dup(STDOUT_FILENO);
    int devnull = open("/dev/null", O_WRONLY);
    if (saved_out < 0 || devnull < 0 || dup2(devnull, STDOUT_FILENO) < 0)
        return 1;
    close(devnull);
    monitor_set_hooks(&HOOKS);
    test_monitor_attached();
    monitor_set_hooks(NULL);
    fflush(stdout);
    if (dup2(saved_out, STDOUT_FILENO) < 0)
        return 1;
    close(saved_out);
    return test_report("test_dry_model");
}
