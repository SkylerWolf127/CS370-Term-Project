/*
 * Phase C: "drying faster than this light explains". Pure window logic
 * driven tick by tick next to the real drying model, then the monitor loop.
 */
#define _POSIX_C_SOURCE 200809L

#include "camera.h"
#include "dry_model.h"
#include "explain.h"
#include "log.h"
#include "monitor.h"
#include "sig.h"
#include "soil_i2c.h"
#include "test.h"

#include <fcntl.h>
#include <signal.h>
#include <stdlib.h>
#include <unistd.h>

#define WORK "build/tests/explain_tmp"
#define NOON ((int64_t)1796212800)  /* 2026-12-02T12:00:00 UTC, a whole hour */
#define IVL 60

static const struct daylight_config DAY_OFF = { false, 0, 0, 60 };

/* The drying model and the window, stepped together as monitor.c does. */
struct sim {
    struct dry_state dry;
    struct explain_state ex;
    struct explain_result last;  /* last closed window */
    int closes;
    int events;
    fixed4_t m;                  /* current moisture */
};

static void sim_init(struct sim *s, struct dry_bucket bright, struct dry_bucket other)
{
    dry_state_init(&s->dry);
    explain_state_init(&s->ex);
    s->dry.bucket[DRY_BRIGHT] = bright;
    s->dry.bucket[DRY_OTHER] = other;
    s->closes = s->events = 0;
    s->m = 800000;
}

static void sim_tick(struct sim *s, int64_t t, enum fusion_light light)
{
    struct dry_input in = { .now = t, .local = { 20261202, 12 * 60 }, .day = &DAY_OFF,
                            .interval_s = IVL, .light_ok = true, .light = light,
                            .soil_ok = true, .moisture = s->m };
    struct dry_state before = s->dry;
    struct dry_result dr;
    struct explain_result r;
    dry_update(&s->dry, &in, &dr);
    explain_step(&s->ex, &before, &in, &r);
    if (r.outcome != EXPLAIN_NONE) {
        s->last = r;
        s->closes++;
    }
    if (r.outcome == EXPLAIN_FAST)
        s->events++;
}

/* `n` ticks after `t0`, moisture falling `drop` per tick. Returns the last time. */
static int64_t sim_run(struct sim *s, int64_t t0, int n, fixed4_t drop, enum fusion_light light)
{
    for (int k = 1; k <= n; k++) {
        s->m -= drop;
        sim_tick(s, t0 + (int64_t)k * IVL, light);
    }
    return t0 + (int64_t)n * IVL;
}

/* A first reading at `t0` (it closes an empty window if on the hour). */
static void sim_prime(struct sim *s, int64_t t0, enum fusion_light light)
{
    sim_tick(s, t0, light);
    s->closes = s->events = 0;
}

#define B(rate) ((struct dry_bucket){ (rate), 3600 })  /* 1 h at `rate` 0.0001 %/h */

/* 0.0500 points/min = 3.0000 %/h: normal in sun, suspicious in shade. */
static void test_same_rate_depends_on_light(void)
{
    struct sim dim, sun;
    sim_init(&dim, B(50000), B(10000));  /* bright 5.0 %/h, other 1.0 %/h */
    sim_init(&sun, B(50000), B(10000));
    sim_prime(&dim, NOON, FUSION_LIGHT_DIM);
    sim_prime(&sun, NOON, FUSION_LIGHT_BRIGHT);
    sim_run(&dim, NOON, 60, 500, FUSION_LIGHT_DIM);
    sim_run(&sun, NOON, 60, 500, FUSION_LIGHT_BRIGHT);

    CHECK_EQ(dim.closes, 1);
    CHECK_EQ(dim.last.outcome, EXPLAIN_FAST);
    CHECK_EQ(dim.last.light, DRY_OTHER);
    CHECK_EQ(dim.last.rate, 30000);
    CHECK_EQ(dim.last.expected, 10000);

    CHECK_EQ(sun.closes, 1);
    CHECK_EQ(sun.last.outcome, EXPLAIN_NORMAL);  /* 3.0 < 2 x 5.0 */
    CHECK_EQ(sun.last.light, DRY_BRIGHT);
    CHECK_EQ(sun.last.rate, 30000);
    CHECK_EQ(sun.events, 0);
}

static void test_floor(void)
{
    /* 1.2 %/h is 12x a 0.1 %/h baseline, but under FAST_MIN_RATE (2.0). */
    struct sim s;
    sim_init(&s, B(0), B(1000));
    sim_prime(&s, NOON, FUSION_LIGHT_DIM);
    sim_run(&s, NOON, 60, 200, FUSION_LIGHT_DIM);
    CHECK_EQ(s.last.outcome, EXPLAIN_NORMAL);
    CHECK_EQ(s.last.rate, 12000);
    CHECK_EQ(s.events, 0);

    /* 2.4 %/h against the same baseline: over the floor, flagged. */
    sim_init(&s, B(0), B(1000));
    sim_prime(&s, NOON, FUSION_LIGHT_DIM);
    sim_run(&s, NOON, 60, 400, FUSION_LIGHT_DIM);
    CHECK_EQ(s.last.outcome, EXPLAIN_FAST);
}

static void test_no_baseline(void)
{
    struct sim s;
    sim_init(&s, B(50000), (struct dry_bucket){ 10000, MIN_OBS_S - 1 });
    sim_prime(&s, NOON, FUSION_LIGHT_DIM);
    sim_run(&s, NOON, 60, 2000, FUSION_LIGHT_DIM);  /* 12 %/h */
    CHECK_EQ(s.closes, 1);
    CHECK_EQ(s.last.outcome, EXPLAIN_NO_BASELINE);
    CHECK_EQ(s.events, 0);
}

static void test_coverage(void)
{
    /* 47 intervals = 2820 s < 80 % of 3600 (2880): discarded. */
    struct sim s;
    sim_init(&s, B(50000), B(10000));
    sim_prime(&s, NOON + 13 * IVL, FUSION_LIGHT_DIM);
    sim_run(&s, NOON + 13 * IVL, 47, 500, FUSION_LIGHT_DIM);
    CHECK_EQ(s.closes, 1);
    CHECK_EQ(s.last.outcome, EXPLAIN_LOW_COVERAGE);
    CHECK_EQ(s.events, 0);

    /* 48 intervals = 2880 s: exactly enough. */
    sim_init(&s, B(50000), B(10000));
    sim_prime(&s, NOON + 12 * IVL, FUSION_LIGHT_DIM);
    sim_run(&s, NOON + 12 * IVL, 48, 500, FUSION_LIGHT_DIM);
    CHECK_EQ(s.last.outcome, EXPLAIN_FAST);

    /* Mixed-light intervals do not count as valid either. */
    sim_init(&s, B(50000), B(10000));
    sim_prime(&s, NOON, FUSION_LIGHT_DIM);
    for (int k = 1; k <= 60; k++) {
        s.m -= 500;
        sim_tick(&s, NOON + (int64_t)k * IVL, k % 2 ? FUSION_LIGHT_BRIGHT : FUSION_LIGHT_DIM);
    }
    CHECK_EQ(s.last.outcome, EXPLAIN_LOW_COVERAGE);
}

static void test_watering_window(void)
{
    struct sim s;
    sim_init(&s, B(50000), B(10000));
    sim_prime(&s, NOON, FUSION_LIGHT_DIM);
    int64_t t = sim_run(&s, NOON, 50, 500, FUSION_LIGHT_DIM);
    s.m += 150000;  /* watered at 12:51 */
    sim_tick(&s, t + IVL, FUSION_LIGHT_DIM);
    sim_run(&s, t + IVL, 9, 500, FUSION_LIGHT_DIM);
    CHECK_EQ(s.closes, 1);
    CHECK_EQ(s.last.outcome, EXPLAIN_WATERING);
    CHECK_EQ(s.events, 0);

    /* The settle period runs into the next hour: that window is out too. */
    sim_run(&s, NOON + 3600, 60, 500, FUSION_LIGHT_DIM);
    CHECK_EQ(s.closes, 2);
    CHECK_EQ(s.last.outcome, EXPLAIN_WATERING);
    /* The hour after that is judged again. */
    sim_run(&s, NOON + 7200, 60, 500, FUSION_LIGHT_DIM);
    CHECK_EQ(s.closes, 3);
    CHECK(s.last.outcome == EXPLAIN_FAST || s.last.outcome == EXPLAIN_NORMAL);
}

static void test_one_event_per_window(void)
{
    struct sim s;
    sim_init(&s, B(50000), B(10000));
    sim_prime(&s, NOON, FUSION_LIGHT_DIM);
    /* 3.0 %/h for 2 h against 1.0 %/h. After hour 1 merges, the OTHER
     * bucket is (10000 + 30000) / 2 h = 2.0 %/h, and 3.0 < 4.0: so hour 2
     * is NORMAL. One FAST in total, written at the window's end, not per tick. */
    sim_run(&s, NOON, 120, 500, FUSION_LIGHT_DIM);
    CHECK_EQ(s.closes, 2);
    CHECK_EQ(s.events, 1);
    CHECK_EQ(s.last.outcome, EXPLAIN_NORMAL);
    CHECK_EQ(s.last.expected, 20000);

    /* 9.0 %/h vs 1.0, then 18.0 %/h vs (1.0 + 9.0) / 2 = 5.0: flagged in
     * both windows, still once each. */
    sim_init(&s, B(50000), B(10000));
    sim_prime(&s, NOON, FUSION_LIGHT_DIM);
    sim_run(&s, NOON, 60, 1500, FUSION_LIGHT_DIM);
    sim_run(&s, NOON + 3600, 60, 3000, FUSION_LIGHT_DIM);
    CHECK_EQ(s.closes, 2);
    CHECK_EQ(s.events, 2);
}

static void test_before_merge(void)
{
    /*
     * Baseline 1.0 %/h over 1 h; the window dries at 2.4 %/h. Judged
     * against the baseline BEFORE the merge: 2.4 >= 2 x 1.0, FAST. Judged
     * after it, the bucket would be (10000 + 24000) / 2 h = 1.7 %/h and
     * 2.4 < 3.4: not flagged. So a FAST here proves the order.
     */
    struct sim s;
    sim_init(&s, B(50000), B(10000));
    sim_prime(&s, NOON, FUSION_LIGHT_DIM);
    sim_run(&s, NOON, 60, 400, FUSION_LIGHT_DIM);
    CHECK_EQ(s.last.outcome, EXPLAIN_FAST);
    CHECK_EQ(s.last.expected, 10000);
    CHECK_EQ(s.last.rate, 24000);
    /* ...and the window did reach the long-run bucket. */
    CHECK_EQ(s.dry.bucket[DRY_OTHER].sum_s, 7200);
    CHECK_EQ(s.dry.bucket[DRY_OTHER].sum_drop, 34000);
}

static void test_window_class(void)
{
    /* 45 bright, 1 mixed (skipped), 14 dim: 2700 / 3540 s = 76 % -> BRIGHT. */
    struct sim s;
    sim_init(&s, B(10000), B(10000));
    sim_prime(&s, NOON, FUSION_LIGHT_BRIGHT);
    int64_t t = sim_run(&s, NOON, 45, 500, FUSION_LIGHT_BRIGHT);
    sim_run(&s, t, 15, 500, FUSION_LIGHT_DIM);
    CHECK_EQ(s.last.light, DRY_BRIGHT);

    /* 42 bright, 1 mixed, 17 dim: 2520 / 3540 = 71 % -> OTHER. */
    sim_init(&s, B(10000), B(10000));
    sim_prime(&s, NOON, FUSION_LIGHT_BRIGHT);
    t = sim_run(&s, NOON, 42, 500, FUSION_LIGHT_BRIGHT);
    sim_run(&s, t, 18, 500, FUSION_LIGHT_DIM);
    CHECK_EQ(s.last.light, DRY_OTHER);
}

static void test_missed_boundary(void)
{
    /* No tick lands on 13:00: the window still closes, at the next tick. */
    struct sim s;
    sim_init(&s, B(50000), B(10000));
    sim_prime(&s, NOON, FUSION_LIGHT_DIM);
    sim_run(&s, NOON, 59, 500, FUSION_LIGHT_DIM);  /* up to 12:59 */
    CHECK_EQ(s.closes, 0);
    s.m -= 1000;
    sim_tick(&s, NOON + 3600 + 60, FUSION_LIGHT_DIM);  /* 13:01, a 120 s interval */
    CHECK_EQ(s.closes, 1);
    CHECK_EQ(s.last.outcome, EXPLAIN_FAST);
}

static void test_event_text(void)
{
    struct explain_result r = { EXPLAIN_FAST, DRY_OTHER, 52000, 19000 };
    char buf[160];
    CHECK_STR(explain_event_text(&r, buf, sizeof buf),
              "EVENT drying=FAST rate=5.2000%/h expected=1.9000%/h light=OTHER"
              " maybe=drainage,heat,loose-sensor");
}

/* ---- the real monitor loop --------------------------------------------- */

static time_t g_now;
static int g_ticks, g_stop_after;

static int fake_camera(fixed4_t *level, int timeout_ms,
                       const volatile sig_atomic_t *abort_flag, char *why, size_t why_len)
{
    (void)timeout_ms;
    (void)abort_flag;
    (void)why;
    (void)why_len;
    g_ticks++;
    *level = 100000;  /* dim */
    return CAM_OK;
}

/* Hour 1: 0.6 %/h (the baseline). Hour 2: 3.0 %/h. */
static int fake_soil(bool *id_checked, int32_t dry, int32_t wet,
                     struct soil_i2c_reading *out, char *why, size_t why_len)
{
    (void)dry;
    (void)wet;
    (void)why;
    (void)why_len;
    int k = g_ticks - 1;
    fixed4_t m = 900000 - (k <= 60 ? k * 100 : 6000 + (k - 60) * 500);
    *id_checked = true;
    *out = (struct soil_i2c_reading){ .raw = 1100, .moisture = m, .temp_x10 = 215,
                                      .temp_ok = true };
    return SOIL_I2C_OK;
}

static time_t fake_now(void) { return g_now; }

static void fake_sleep(int sec)
{
    g_now += sec;
    if (g_ticks >= g_stop_after)
        raise(SIGTERM);
}

static const struct monitor_hooks HOOKS = { fake_camera, fake_soil, fake_now, fake_sleep,
                                            "tmpimg" };
static const struct config CFG = { IVL, 500000 };
static const struct soil_config SOIL = { SOIL_BACKEND_I2C, 200, 2000, 500000 };

static char g_buf[1 << 17];

static const char *run_log(bool attach)
{
    CHECK_EQ(system("rm -rf logs state tmpimg && mkdir tmpimg"), 0);
    g_now = (time_t)NOON;
    g_ticks = 0;
    g_stop_after = 121;
    static const struct fusion_config on = { true };
    struct monitor_state m;
    monitor_init(&m);
    monitor_set_fusion(&on);
    monitor_attach_dry_model(true);
    monitor_attach_explain(attach);
    CHECK_EQ(monitor_run(&m, &CFG, &SOIL, &DAY_OFF), MONITOR_TERMINATE);
    CHECK_EQ(monitor_close(&m), 0);
    monitor_attach_explain(false);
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

static void test_monitor(void)
{
    const char *log = run_log(true);
    CHECK_EQ(count(log, "EVENT drying="), 1);
    CHECK_EQ(count(log, "2026-12-02T14:00:00 EVENT drying=FAST rate=3.0000%/h"
                        " expected=0.6000%/h light=OTHER maybe=drainage,heat,loose-sensor\n"),
             1);
    /* Detached: the drying model runs, the check does not. */
    log = run_log(false);
    CHECK_EQ(count(log, "EVENT drying="), 0);
    CHECK_EQ(count(log, " dry_other="), 121);
}

int main(void)
{
    setenv("TZ", "UTC", 1);
    tzset();
    if (system("rm -rf " WORK " && mkdir -p " WORK) != 0 || chdir(WORK) != 0)
        return 1;
    if (sig_install() != 0)
        return 1;

    test_same_rate_depends_on_light();
    test_floor();
    test_no_baseline();
    test_coverage();
    test_watering_window();
    test_one_event_per_window();
    test_before_merge();
    test_window_class();
    test_missed_boundary();
    test_event_text();

    fflush(stdout);
    int saved_out = dup(STDOUT_FILENO);
    int devnull = open("/dev/null", O_WRONLY);
    if (saved_out < 0 || devnull < 0 || dup2(devnull, STDOUT_FILENO) < 0)
        return 1;
    close(devnull);
    monitor_set_hooks(&HOOKS);
    test_monitor();
    monitor_set_hooks(NULL);
    fflush(stdout);
    if (dup2(saved_out, STDOUT_FILENO) < 0)
        return 1;
    close(saved_out);
    return test_report("test_explain");
}
