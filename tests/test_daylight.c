/*
 * Day/night light accounting, baseline capture, the new config keys, and
 * the daylight log fields. All hardware-free: a fake clock and a fake
 * capture function stand in for the Pi.
 */
#define _POSIX_C_SOURCE 200809L

#include "config.h"
#include "daylight.h"
#include "log.h"
#include "test.h"

#include <dirent.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>

#define WORK "build/tests/daylight_tmp"
#define CONF WORK "/plantsense.conf"

#define D1 20261202
#define D2 20261203
#define HM(h, m) ((h) * 60 + (m))
#define OPT ((fixed4_t)600000)  /* optimal light 60.0000 */
#define IVL 1800                /* 30-minute ticks */

/* 07:00-17:00, goal 6.0 h */
static const struct daylight_config DAY = { true, HM(7, 0), HM(17, 0), 60 };

static struct daylight_clock clk(int32_t date, int h, int m)
{
    return (struct daylight_clock){ date, HM(h, m) };
}

static void test_is_daytime(void)
{
    const int rise = HM(7, 0), set = HM(17, 0);
    CHECK(!is_daytime(rise - 1, rise, set));
    CHECK(is_daytime(rise, rise, set));
    CHECK(is_daytime(set - 1, rise, set));
    CHECK(!is_daytime(set, rise, set));
    CHECK(!is_daytime(0, rise, set));  /* midnight */
}

static void test_parse(void)
{
    int m = -1;
    CHECK_EQ(daylight_parse_hhmm("00:00", &m), 0);
    CHECK_EQ(m, 0);
    CHECK_EQ(daylight_parse_hhmm(" 23:59\n", &m), 0);
    CHECK_EQ(m, 1439);
    CHECK_EQ(daylight_parse_hhmm("07:05", &m), 0);
    CHECK_EQ(m, 425);
    static const char *const bad_hm[] = {
        "7:5", "7:05", "07:5", "24:00", "07:60", "99:99", "", "sunrise", "07-00",
        "07:00x", "07:00 08:00", "-7:00", "+07:00", "0700", "07:000", "07::0",
    };
    for (size_t i = 0; i < sizeof bad_hm / sizeof bad_hm[0]; i++) {
        m = 42;
        CHECK_EQ(daylight_parse_hhmm(bad_hm[i], &m), -1);
        CHECK_EQ(m, 42);
    }

    int32_t t = -1;
    CHECK_EQ(daylight_parse_hours("0.1", &t), 0);
    CHECK_EQ(t, 1);
    CHECK_EQ(daylight_parse_hours(" 24.0\n", &t), 0);
    CHECK_EQ(t, 240);
    CHECK_EQ(daylight_parse_hours("24", &t), 0);
    CHECK_EQ(t, 240);
    CHECK_EQ(daylight_parse_hours("6", &t), 0);
    CHECK_EQ(t, 60);
    CHECK_EQ(daylight_parse_hours("6.5", &t), 0);
    CHECK_EQ(t, 65);
    static const char *const bad_h[] = {
        "", "0", "0.0", "24.1", "25", "6.55", "6.", ".5", "-1", "+6", "six", "6h",
        "6,5", "1e1", "99999999999999999999",
    };
    for (size_t i = 0; i < sizeof bad_h / sizeof bad_h[0]; i++) {
        t = 42;
        CHECK_EQ(daylight_parse_hours(bad_h[i], &t), -1);
        CHECK_EQ(t, 42);
    }
}

/* One tick at `c`. */
static struct daylight_tick tick(struct daylight_state *st, struct light_stats *ls,
                                 struct daylight_clock c, bool ok, fixed4_t level)
{
    struct daylight_tick t;
    CHECK_EQ(daylight_step(st, &DAY, ls, OPT, IVL, c, ok, level, &t), 0);
    return t;
}

static void test_accounting(void)
{
    struct daylight_state st;
    struct light_stats ls;
    daylight_state_init(&st);
    light_stats_init(&ls);
    struct daylight_tick t;
    fixed4_t avg;

    /* Mid-day start: first tick at noon, dim, total starts at zero. */
    t = tick(&st, &ls, clk(D1, 12, 0), true, OPT - LIGHT_BAND - 1);
    CHECK_EQ(t.now, DAYLIGHT_DIM);
    CHECK_EQ(st.today_s, 0);
    CHECK_EQ(ls.count, 1);  /* dim daytime readings still feed the average */

    /* Bright: exactly at the band edge, and brighter than the baseline. */
    t = tick(&st, &ls, clk(D1, 12, 30), true, OPT - LIGHT_BAND);
    CHECK_EQ(t.now, DAYLIGHT_BRIGHT);
    CHECK_EQ(st.today_s, IVL);
    t = tick(&st, &ls, clk(D1, 13, 0), true, LIGHT_LEVEL_MAX);
    CHECK_EQ(t.now, DAYLIGHT_BRIGHT);
    CHECK_EQ(st.today_s, 2 * IVL);

    /* Failed capture adds nothing and stays out of the average. */
    t = tick(&st, &ls, clk(D1, 13, 30), false, LIGHT_LEVEL_MAX);
    CHECK_EQ(t.now, DAYLIGHT_FAILED);
    CHECK_EQ(st.today_s, 2 * IVL);
    CHECK_EQ(ls.count, 3);

    /* Night: no light added, avg carried over unchanged. */
    CHECK_EQ(light_stats_avg(&ls, &avg), 0);
    const fixed4_t before = avg;
    t = tick(&st, &ls, clk(D1, 17, 0), true, LIGHT_LEVEL_MAX);
    CHECK_EQ(t.now, DAYLIGHT_NIGHT);
    CHECK_EQ(t.verdict, DAYLIGHT_V_NIGHT);
    CHECK_EQ(st.today_s, 2 * IVL);
    CHECK_EQ(ls.count, 3);
    CHECK_EQ(light_stats_avg(&ls, &avg), 0);
    CHECK_EQ(avg, before);

    /* Before sunrise on the next date: still yesterday's total. */
    tick(&st, &ls, clk(D2, 6, 59), true, LIGHT_LEVEL_MAX);
    CHECK_EQ(st.today_s, 2 * IVL);
    /* First tick at sunrise on the new date resets, then counts. */
    t = tick(&st, &ls, clk(D2, 7, 0), true, LIGHT_LEVEL_MAX);
    CHECK_EQ(t.now, DAYLIGHT_BRIGHT);
    CHECK_EQ(st.today_s, IVL);
    CHECK_EQ(st.date, D2);

    /* A reading the stats reject counts as a failed tick. */
    struct daylight_tick bad;
    CHECK_EQ(daylight_step(&st, &DAY, &ls, OPT, IVL, clk(D2, 7, 30), true,
                           LIGHT_LEVEL_MAX + 1, &bad), -1);
    CHECK_EQ(bad.now, DAYLIGHT_FAILED);
    CHECK_EQ(st.today_s, IVL);
}

static void test_verdict(void)
{
    const int set = HM(17, 0);
    const int64_t goal = 6 * 3600;

    /* GOAL MET exactly at the goal, not a second before. */
    CHECK_EQ(daylight_verdict(goal, 60, HM(12, 0), set), DAYLIGHT_V_MET);
    CHECK_EQ(daylight_verdict(goal + 1, 60, HM(12, 0), set), DAYLIGHT_V_MET);
    CHECK(daylight_verdict(goal - 1, 60, HM(16, 59), set) != DAYLIGHT_V_MET);

    /* Nothing yet: 6 h left exactly at 11:00 is still achievable; a minute
     * later it is not. One 30-minute tick either side too. */
    CHECK_EQ(daylight_verdict(0, 60, HM(11, 0), set), DAYLIGHT_V_OK);
    CHECK_EQ(daylight_verdict(0, 60, HM(11, 1), set), DAYLIGHT_V_MORE);
    CHECK_EQ(daylight_verdict(0, 60, HM(10, 30), set), DAYLIGHT_V_OK);
    CHECK_EQ(daylight_verdict(0, 60, HM(11, 30), set), DAYLIGHT_V_MORE);

    /* With 2 h banked the boundary moves to 13:00. */
    CHECK_EQ(daylight_verdict(2 * 3600, 60, HM(13, 0), set), DAYLIGHT_V_OK);
    CHECK_EQ(daylight_verdict(2 * 3600, 60, HM(13, 1), set), DAYLIGHT_V_MORE);
    CHECK_EQ(daylight_verdict(2 * 3600, 60, HM(12, 30), set), DAYLIGHT_V_OK);
    CHECK_EQ(daylight_verdict(2 * 3600, 60, HM(13, 30), set), DAYLIGHT_V_MORE);

    CHECK_STR(daylight_verdict_str(DAYLIGHT_V_MET), "LIGHT GOAL MET");
    CHECK_STR(daylight_verdict_str(DAYLIGHT_V_MORE), "NEEDS MORE LIGHT");
    CHECK_STR(daylight_verdict_str(DAYLIGHT_V_OK), "LIGHT OK");
    CHECK_STR(daylight_verdict_str(DAYLIGHT_V_NIGHT), "NIGHT");

    /* Through daylight_step: the 12th bright 30-minute tick meets 6.0 h. */
    struct daylight_state st;
    struct light_stats ls;
    daylight_state_init(&st);
    light_stats_init(&ls);
    struct daylight_tick t = { 0 };
    for (int i = 0; i < 12; i++) {
        t = tick(&st, &ls, clk(D1, 7 + i / 2, (i % 2) * 30), true, OPT);
        CHECK_EQ(t.verdict, i < 11 ? DAYLIGHT_V_OK : DAYLIGHT_V_MET);
    }
}

static void test_summary(void)
{
    struct daylight_state st;
    struct light_stats ls;
    struct daylight_tick t;

    /* Missed day: one bright hour, then sunset. */
    daylight_state_init(&st);
    light_stats_init(&ls);
    tick(&st, &ls, clk(D1, 6, 30), true, OPT);  /* before sunrise */
    tick(&st, &ls, clk(D1, 9, 0), true, OPT);
    t = tick(&st, &ls, clk(D1, 9, 30), true, OPT);
    CHECK(!t.summary);
    t = tick(&st, &ls, clk(D1, 17, 0), true, OPT);  /* exactly sunset */
    CHECK(t.summary);
    CHECK_EQ(t.summary_s, 2 * IVL);
    CHECK(!t.summary_met);
    t = tick(&st, &ls, clk(D1, 17, 30), true, OPT);
    CHECK(!t.summary);  /* once per day */
    t = tick(&st, &ls, clk(D2, 2, 0), true, OPT);
    CHECK(!t.summary);

    /* Met day. */
    for (int i = 0; i < 12; i++)
        tick(&st, &ls, clk(D2, 7 + i / 2, (i % 2) * 30), true, OPT);
    t = tick(&st, &ls, clk(D2, 18, 0), false, 0);  /* even a failed tick closes it */
    CHECK(t.summary);
    CHECK_EQ(t.summary_s, 12 * IVL);
    CHECK(t.summary_met);

    /* Night-only: started after sunset, runs through the night. */
    daylight_state_init(&st);
    light_stats_init(&ls);
    for (int h = 18; h < 24; h++) {
        t = tick(&st, &ls, clk(D1, h, 0), true, OPT);
        CHECK(!t.summary);
    }
    for (int h = 0; h < 7; h++) {
        t = tick(&st, &ls, clk(D2, h, 0), true, OPT);
        CHECK(!t.summary);
    }

    /* Ticks so sparse the next one lands at night on a later date. */
    daylight_state_init(&st);
    light_stats_init(&ls);
    tick(&st, &ls, clk(D1, 16, 0), true, OPT);
    t = tick(&st, &ls, clk(D2, 3, 0), true, OPT);
    CHECK(t.summary);
    CHECK_EQ(t.summary_s, IVL);

    char line[LOG_LINE_MAX];
    const time_t when = 1796207400 + 6 * 3600 + 6 * 60;  /* 2026-12-02T16:36:00 UTC */
    log_format_day_summary(line, sizeof line, when, 41 * 360 + 359, 60, false);
    CHECK_STR(line, "2026-12-02T16:36:00 DAY SUMMARY light=4.1h/6.0h NEEDS MORE LIGHT");
    log_format_day_summary(line, sizeof line, when, 6 * 3600, 60, true);
    CHECK_STR(line, "2026-12-02T16:36:00 DAY SUMMARY light=6.0h/6.0h GOAL MET");
}

/* Fake camera: plays back a script of (status, level) per frame. */
static struct { int rc; fixed4_t level; } g_frames[BASELINE_FRAMES];
static int g_calls;
static volatile sig_atomic_t g_abort;
static int g_abort_after;  /* set g_abort after this many calls; 0 = never */

static int fake_capture(fixed4_t *level, int timeout_ms,
                        const volatile sig_atomic_t *abort_flag, char *why, size_t why_len)
{
    (void)timeout_ms;
    (void)abort_flag;
    int i = g_calls++;
    if (g_abort_after && g_calls >= g_abort_after)
        g_abort = 1;
    if (g_frames[i].rc != 0) {
        snprintf(why, why_len, "fake frame %d failed", i + 1);
        return g_frames[i].rc;
    }
    *level = g_frames[i].level;
    return 0;
}

static int run_baseline(fixed4_t a, fixed4_t b, fixed4_t c, fixed4_t *out)
{
    g_frames[0].rc = g_frames[1].rc = g_frames[2].rc = 0;
    g_frames[0].level = a;
    g_frames[1].level = b;
    g_frames[2].level = c;
    g_calls = 0;
    g_abort = 0;
    g_abort_after = 0;
    char why[64];
    return baseline_capture(fake_capture, 1000, &g_abort, 99, out, why, sizeof why);
}

static void test_baseline(void)
{
    fixed4_t v = -1;
    CHECK_EQ(run_baseline(1, 1, 2, &v), 0);  /* 1.333 -> 1 */
    CHECK_EQ(v, 1);
    CHECK_EQ(g_calls, 3);
    CHECK_EQ(run_baseline(1, 2, 2, &v), 0);  /* 1.667 -> 2 */
    CHECK_EQ(v, 2);
    CHECK_EQ(run_baseline(612000, 612001, 612001, &v), 0);  /* 61.2000|67 -> 61.2001 */
    CHECK_EQ(v, 612001);
    CHECK_EQ(run_baseline(0, 0, 0, &v), 0);
    CHECK_EQ(v, 0);
    CHECK_EQ(run_baseline(LIGHT_LEVEL_MAX, LIGHT_LEVEL_MAX, LIGHT_LEVEL_MAX, &v), 0);
    CHECK_EQ(v, LIGHT_LEVEL_MAX);

    /* Failed middle frame fails the whole capture; third never taken. */
    g_frames[0].rc = 0;
    g_frames[1].rc = 4;
    g_frames[2].rc = 0;
    g_calls = 0;
    g_abort = 0;
    g_abort_after = 0;
    v = 77;
    char why[64];
    CHECK_EQ(baseline_capture(fake_capture, 1000, &g_abort, 99, &v, why, sizeof why), 4);
    CHECK_EQ(v, 77);
    CHECK_EQ(g_calls, 2);
    CHECK_STR(why, "fake frame 2 failed");

    /* SIGINT/SIGTERM flag raised during frame 1 stops before frame 2. */
    g_frames[1].rc = 0;
    g_calls = 0;
    g_abort = 0;
    g_abort_after = 1;
    CHECK_EQ(baseline_capture(fake_capture, 1000, &g_abort, 99, &v, why, sizeof why), 99);
    CHECK_EQ(g_calls, 1);
    CHECK_EQ(v, 77);

    /* Out-of-range frame is rejected. */
    CHECK_EQ(run_baseline(1, LIGHT_LEVEL_MAX + 1, 1, &v), -1);

    /* Warnings, on the rounded mean. */
    CHECK_EQ(baseline_warning(950000), 1);
    CHECK_EQ(baseline_warning(949999), 0);
    CHECK_EQ(baseline_warning(50001), 0);
    CHECK_EQ(baseline_warning(50000), -1);
    CHECK_EQ(run_baseline(950000, 950000, 949999, &v), 0);  /* 949999.67 -> 950000 */
    CHECK_EQ(baseline_warning(v), 1);
    CHECK_EQ(run_baseline(950000, 949999, 949999, &v), 0);  /* 949999.33 -> 949999 */
    CHECK_EQ(baseline_warning(v), 0);
}

static void write_file(const char *path, const char *text)
{
    FILE *f = fopen(path, "w");
    CHECK(f != NULL);
    if (f) {
        fputs(text, f);
        fclose(f);
    }
}

static void test_config(void)
{
    char why[128];
    const struct config cout = { 300, 123456 };
    const struct soil_config sout = { SOIL_BACKEND_GPIO, 345, 1015, 654321 };
    const struct daylight_config dout = { true, HM(6, 45), HM(19, 5), 65 };
    struct config cin = { 0, 0 };
    struct soil_config sin = { SOIL_BACKEND_I2C, 0, 0, 0 };
    struct daylight_config din = { false, 1, 2, 3 };

    /* Every setting survives save -> load. */
    CHECK_EQ(config_save_settings(CONF, &cout, &sout, &dout), CONFIG_OK);
    CHECK_EQ(config_load_settings(CONF, &cin, &sin, &din, why, sizeof why), CONFIG_OK);
    CHECK_EQ(cin.interval_s, 300);
    CHECK_EQ(cin.optimal_light, 123456);
    CHECK_EQ(sin.backend, SOIL_BACKEND_GPIO);
    CHECK_EQ(sin.dry_raw, 345);
    CHECK_EQ(sin.wet_raw, 1015);
    CHECK_EQ(sin.optimal, 654321);
    CHECK(din.enabled);
    CHECK_EQ(din.sunrise_min, HM(6, 45));
    CHECK_EQ(din.sunset_min, HM(19, 5));
    CHECK_EQ(din.light_tenths, 65);
    CHECK(access(CONF ".tmp", F_OK) != 0);

    /* Unset sunrise/sunset round-trips as unset; light_hours still kept. */
    const struct daylight_config off = { false, 0, 0, 240 };
    din = dout;
    CHECK_EQ(config_save_settings(CONF, &cout, &sout, &off), CONFIG_OK);
    CHECK_EQ(config_load_settings(CONF, &cin, &sin, &din, why, sizeof why), CONFIG_OK);
    CHECK(!din.enabled);
    CHECK_EQ(din.light_tenths, 240);
    CHECK_EQ(sin.optimal, 654321);

    /* Missing file and missing keys: feature off, default goal. */
    unlink(CONF);
    din = dout;
    CHECK_EQ(config_load_settings(CONF, &cin, &sin, &din, why, sizeof why), CONFIG_OK);
    CHECK(!din.enabled);
    CHECK_EQ(din.light_tenths, LIGHT_HOURS_DEFAULT_TENTHS);
    write_file(CONF, "interval_seconds=90\n");
    din = dout;
    CHECK_EQ(config_load_settings(CONF, &cin, &sin, &din, why, sizeof why), CONFIG_OK);
    CHECK(!din.enabled);

    write_file(CONF, " sunrise = 07:00 \nsunset=17:30\nlight_hours=4.5\n");
    CHECK_EQ(config_load_settings(CONF, &cin, &sin, &din, why, sizeof why), CONFIG_OK);
    CHECK(din.enabled);
    CHECK_EQ(din.sunrise_min, 420);
    CHECK_EQ(din.sunset_min, 1050);
    CHECK_EQ(din.light_tenths, 45);

    static const char *const bad[] = {
        "sunrise=07:00\n",                    /* only one of the pair */
        "sunset=17:00\n",
        "sunrise=17:00\nsunset=07:00\n",      /* overnight */
        "sunrise=12:00\nsunset=12:00\n",      /* equal */
        "sunrise=7:5\nsunset=17:00\n",
        "sunrise=24:00\nsunset=17:00\n",
        "sunrise=07:60\nsunset=17:00\n",
        "sunrise=dawn\nsunset=17:00\n",
        "light_hours=0\n",
        "light_hours=24.5\n",
        "light_hours=6.25\n",
        "light_hours=\n",
    };
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        struct config keep = { 77, 77 };
        struct daylight_config dkeep = dout;
        write_file(CONF, bad[i]);
        CHECK_EQ(config_load_settings(CONF, &keep, &sin, &dkeep, why, sizeof why),
                 CONFIG_E_MALFORMED);
        CHECK_EQ(keep.interval_s, 77);
        CHECK_EQ(dkeep.sunrise_min, dout.sunrise_min);
        CHECK_EQ(dkeep.light_tenths, dout.light_tenths);
    }

    /* Invalid pair in memory is omitted on save, never written as junk. */
    const struct daylight_config badpair = { true, HM(18, 0), HM(6, 0), 60 };
    CHECK_EQ(config_save_settings(CONF, &cout, &sout, &badpair), CONFIG_OK);
    din = dout;
    CHECK_EQ(config_load_settings(CONF, &cin, &sin, &din, why, sizeof why), CONFIG_OK);
    CHECK(!din.enabled);
}

/* The legacy wrappers drop keys on save; no production file may call them. */
static void test_no_wrappers_in_production(void)
{
    static const char *const banned[] = {
        "config_load_all(", "config_save_all(", "config_load(", "config_save(",
    };
    DIR *d = opendir("src");
    CHECK(d != NULL);
    if (!d)
        return;
    int files = 0;
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        size_t n = strlen(e->d_name);
        if (n < 3 || strcmp(e->d_name + n - 2, ".c") != 0 || strcmp(e->d_name, "config.c") == 0)
            continue;
        char path[512], text[65536];
        snprintf(path, sizeof path, "src/%s", e->d_name);
        FILE *f = fopen(path, "r");
        CHECK(f != NULL);
        if (!f)
            continue;
        size_t got = fread(text, 1, sizeof text - 1, f);
        CHECK(feof(f));  /* whole file read */
        fclose(f);
        text[got] = '\0';
        files++;
        for (size_t i = 0; i < sizeof banned / sizeof banned[0]; i++) {
            if (strstr(text, banned[i])) {
                fprintf(stderr, "%s calls legacy %s\n", path, banned[i]);
                CHECK(0);
            }
        }
    }
    closedir(d);
    CHECK(files >= 5);  /* actually scanned main.c, menu.c, monitor.c, ... */
}

static void test_log_format(void)
{
    char line[LOG_LINE_MAX], off[LOG_LINE_MAX];
    const time_t t = 1796207400;  /* 2026-12-02T10:30:00 UTC */
    const struct soil_i2c_reading soil = { 412, 571234, 215, true };
    const fixed4_t avg = 580412;

    /* Day, bright. */
    log_format_reading_str(line, sizeof line, t, 612000, &avg, "LIGHT OK");
    log_append_soil_i2c(line, sizeof line, NULL, &soil, "SOIL OK");
    log_append_daylight(line, sizeof line, DAYLIGHT_BRIGHT, 9000, 60);
    CHECK_STR(line, "2026-12-02T10:30:00 level=61.2000 avg=58.0412 LIGHT OK soil=57.1234"
                    " raw=412 temp=21.5 SOIL OK now=BRIGHT light_today=2.5h/6.0h");

    /* Day, dim, cannot catch up. Hours round down: 8999 s is 2.4 h. */
    log_format_reading_str(line, sizeof line, t, 100000, &avg, "NEEDS MORE LIGHT");
    log_append_soil_i2c(line, sizeof line, NULL, &soil, "SOIL OK");
    log_append_daylight(line, sizeof line, DAYLIGHT_DIM, 8999, 60);
    CHECK_STR(line, "2026-12-02T10:30:00 level=10.0000 avg=58.0412 NEEDS MORE LIGHT"
                    " soil=57.1234 raw=412 temp=21.5 SOIL OK now=DIM light_today=2.4h/6.0h");

    /* Night, avg carried over; and night before any daytime reading. */
    log_format_reading_str(line, sizeof line, t, 3, &avg, "NIGHT");
    log_append_soil_i2c(line, sizeof line, NULL, &soil, "SOIL OK");
    log_append_daylight(line, sizeof line, DAYLIGHT_NIGHT, 21600, 60);
    CHECK_STR(line, "2026-12-02T10:30:00 level=0.0003 avg=58.0412 NIGHT soil=57.1234"
                    " raw=412 temp=21.5 SOIL OK now=NIGHT light_today=6.0h/6.0h");
    log_format_reading_str(line, sizeof line, t, 3, NULL, "NIGHT");
    log_append_daylight(line, sizeof line, DAYLIGHT_NIGHT, 0, 240);
    CHECK_STR(line, "2026-12-02T10:30:00 level=0.0003 avg=NA NIGHT"
                    " now=NIGHT light_today=0.0h/24.0h");

    /* Feature off: the old formatter is byte-for-byte what it always was. */
    log_format_reading(off, sizeof off, t, 612000, avg, VERDICT_MORE);
    log_append_soil_i2c(off, sizeof off, NULL, &soil, "SOIL OK");
    CHECK_STR(off, "2026-12-02T10:30:00 level=61.2000 avg=58.0412 NEEDS MORE LIGHT"
                   " soil=57.1234 raw=412 temp=21.5 SOIL OK");

    log_format_clock(line, sizeof line, t);
    CHECK_STR(line, "2026-12-02T10:30:00 CLOCK local=2026-12-02 10:30:00 utc_offset=+0000"
                    " (day/night mode trusts this clock)");
}

int main(void)
{
    setenv("TZ", "UTC", 1);
    tzset();
    mkdir("build", 0755);
    mkdir("build/tests", 0755);
    mkdir(WORK, 0755);

    test_is_daytime();
    test_parse();
    test_accounting();
    test_verdict();
    test_summary();
    test_baseline();
    test_config();
    test_no_wrappers_in_production();
    test_log_format();
    return test_report("test_daylight");
}
