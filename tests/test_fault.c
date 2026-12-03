/*
 * M4 fault-recovery building blocks, hardware-free: sensor health state
 * machine, state file, atomic writes with injected failures, the instance
 * lock, partial-line detection, clock sanity with a fake clock, stale temp
 * image cleanup, fsync counting, and the new log line formats.
 */
#define _POSIX_C_SOURCE 200809L

#include "camera.h"
#include "clockcheck.h"
#include "config.h"
#include "durable.h"
#include "health.h"
#include "log.h"
#include "state.h"
#include "test.h"

#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>

#define WORK "build/tests/fault_tmp"
#define T0 ((time_t)1796229600)  /* 2026-12-02T16:40:00 UTC */

static void write_file(const char *path, const char *data, size_t len)
{
    FILE *f = fopen(path, "wb");
    CHECK(f != NULL);
    if (!f)
        return;
    CHECK_EQ(fwrite(data, 1, len, f), len);
    fclose(f);
}

static size_t read_file(const char *path, char *buf, size_t len)
{
    FILE *f = fopen(path, "rb");
    if (!f)
        return 0;
    size_t n = fread(buf, 1, len - 1, f);
    buf[n] = '\0';
    fclose(f);
    return n;
}

/* ---- health ------------------------------------------------------------ */

static void test_health(void)
{
    struct sensor_health h;
    health_init(&h);
    int64_t down = -1;

    CHECK_EQ(health_update(&h, false, T0, "a", &down), HEALTH_NONE);       /* 1 */
    CHECK_EQ(health_update(&h, false, T0 + 60, "b", &down), HEALTH_NONE);  /* 2 */
    CHECK_EQ(h.state, SENSOR_OK);
    CHECK_EQ(health_update(&h, false, T0 + 120, "no device at 0x36", &down), HEALTH_LOST);
    CHECK_EQ(h.state, SENSOR_LOST);
    CHECK_EQ(h.fails, SENSOR_LOST_AFTER);
    CHECK_STR(h.reason, "no device at 0x36");
    for (int i = 0; i < 50; i++)  /* no repeats while LOST */
        CHECK_EQ(health_update(&h, false, T0 + 180 + i, "x", &down), HEALTH_NONE);
    CHECK_EQ(h.state, SENSOR_LOST);

    CHECK_EQ(health_update(&h, true, T0 + 360, NULL, &down), HEALTH_RECOVERED);
    CHECK_EQ(down, 240);  /* from the LOST transition at T0+120 */
    CHECK_EQ(h.state, SENSOR_OK);
    CHECK_EQ(health_update(&h, true, T0 + 420, NULL, &down), HEALTH_NONE);

    /* A failure after recovery starts a new episode from zero. */
    CHECK_EQ(health_update(&h, false, T0 + 480, "c", &down), HEALTH_NONE);
    CHECK_EQ(health_update(&h, false, T0 + 540, "c", &down), HEALTH_NONE);
    CHECK_EQ(health_update(&h, false, T0 + 600, "c", &down), HEALTH_LOST);
    CHECK_EQ(health_update(&h, true, T0 + 660, NULL, &down), HEALTH_RECOVERED);
    CHECK_EQ(down, 60);

    /* A success between failures resets the count. */
    health_init(&h);
    health_update(&h, false, T0, "a", NULL);
    health_update(&h, false, T0, "a", NULL);
    CHECK_EQ(health_update(&h, true, T0, NULL, NULL), HEALTH_NONE);
    health_update(&h, false, T0, "a", NULL);
    CHECK_EQ(health_update(&h, false, T0, "a", NULL), HEALTH_NONE);
    CHECK_EQ(h.state, SENSOR_OK);

    /* Two sensors are independent. */
    struct sensor_health cam, soil;
    health_init(&cam);
    health_init(&soil);
    for (int i = 0; i < 3; i++) {
        health_update(&cam, false, T0 + i, "cam", NULL);
        CHECK_EQ(health_update(&soil, true, T0 + i, NULL, NULL), HEALTH_NONE);
    }
    CHECK_EQ(cam.state, SENSOR_LOST);
    CHECK_EQ(soil.state, SENSOR_OK);
}

/* ---- state file -------------------------------------------------------- */

#define STATE WORK "/state.txt"

static const struct run_state SAMPLE = {
    .running = true,
    .last_tick = 1796229660,
    .session = "session_20261202_160000.txt",
    .light_date = 20261202,
    .light_today_s = 9000,
    .light_summary_done = false,
};

static void test_state_roundtrip(void)
{
    char why[160] = "";
    struct run_state got;
    unlink(STATE);
    CHECK_EQ(state_load(STATE, &got, why, sizeof why), STATE_MISSING);

    CHECK_EQ(state_save(STATE, &SAMPLE), 0);
    memset(&got, 0, sizeof got);
    CHECK_EQ(state_load(STATE, &got, why, sizeof why), STATE_LOADED);
    CHECK(got.running);
    CHECK_EQ(got.last_tick, SAMPLE.last_tick);
    CHECK_STR(got.session, SAMPLE.session);
    CHECK_EQ(got.light_date, SAMPLE.light_date);
    CHECK_EQ(got.light_today_s, SAMPLE.light_today_s);
    CHECK(!got.light_summary_done);

    struct run_state clean = SAMPLE;
    clean.running = false;
    clean.light_summary_done = true;
    CHECK_EQ(state_save(STATE, &clean), 0);
    CHECK_EQ(state_load(STATE, &got, why, sizeof why), STATE_LOADED);
    CHECK(!got.running);
    CHECK(got.light_summary_done);
    CHECK(access(STATE ".tmp", F_OK) != 0);  /* no temp left behind */

    /* Optional status keys round-trip... */
    struct run_state status = SAMPLE;
    status.started = 1796229000;
    status.camera_lost = true;
    CHECK_EQ(state_save(STATE, &status), 0);
    CHECK_EQ(state_load(STATE, &got, why, sizeof why), STATE_LOADED);
    CHECK_EQ(got.started, 1796229000);
    CHECK(got.camera_lost);
    CHECK(!got.soil_lost);
    /* ...a bad value in one is still corrupt... */
    const char *badopt = "camera=MAYBE\nrunning=1\nlast_tick=5\nsession=s.txt\n"
                         "light_date=0\nlight_today=0\nlight_summary_done=0\n";
    write_file(STATE, badopt, strlen(badopt));
    CHECK_EQ(state_load(STATE, &got, why, sizeof why), STATE_CORRUPT);

    /* ...and they may be absent (files from before they existed). Unknown
     * keys are ignored. */
    const char *extra = "running=1\nfuture_key=whatever\nlast_tick=5\nsession=s.txt\n"
                        "light_date=0\nlight_today=0\nlight_summary_done=0\n";
    write_file(STATE, extra, strlen(extra));
    CHECK_EQ(state_load(STATE, &got, why, sizeof why), STATE_LOADED);
    CHECK_EQ(got.last_tick, 5);
    CHECK_EQ(got.started, 0);
    CHECK(!got.camera_lost);
}

static void test_state_bad(void)
{
    char why[160];
    char full[512];
    CHECK_EQ(state_save(STATE, &SAMPLE), 0);
    size_t n = read_file(STATE, full, sizeof full);
    CHECK(n > 20);

    struct run_state got = { .last_tick = 777 };
    /* Truncated at every possible length: never LOADED, never crashes. */
    for (size_t cut = 0; cut < n; cut++) {
        write_file(STATE, full, cut);
        why[0] = '\0';
        CHECK_EQ(state_load(STATE, &got, why, sizeof why), STATE_CORRUPT);
        CHECK(why[0] != '\0');
    }
    CHECK_EQ(got.last_tick, 777);  /* untouched on failure */

    static const char *const corrupt[] = {
        "garbage\n",
        "running=7\nlast_tick=1\nsession=a\nlight_date=0\nlight_today=0\nlight_summary_done=0\n",
        "running=1\nlast_tick=-5\nsession=a\nlight_date=0\nlight_today=0\nlight_summary_done=0\n",
        "running=1\nlast_tick=99999999999999999999999\nsession=a\nlight_date=0\n"
        "light_today=0\nlight_summary_done=0\n",
        "running=1\nlast_tick=1\nsession=../../etc/passwd\nlight_date=0\nlight_today=0\n"
        "light_summary_done=0\n",
        "running=1\nlast_tick=1\nsession=\nlight_date=0\nlight_today=0\nlight_summary_done=0\n",
        "running=1\nlast_tick=1\nsession=a\nlight_date=0\nlight_today=99999\n"
        "light_summary_done=0\n",
        "running=1\nlast_tick=1x\nsession=a\nlight_date=0\nlight_today=0\nlight_summary_done=0\n",
    };
    for (size_t i = 0; i < sizeof corrupt / sizeof corrupt[0]; i++) {
        write_file(STATE, corrupt[i], strlen(corrupt[i]));
        CHECK_EQ(state_load(STATE, &got, why, sizeof why), STATE_CORRUPT);
    }

    /* Binary junk and an overlong line. */
    char junk[1024];
    for (size_t i = 0; i < sizeof junk; i++)
        junk[i] = (char)(i * 37 + 11);
    write_file(STATE, junk, sizeof junk);
    CHECK_EQ(state_load(STATE, &got, why, sizeof why), STATE_CORRUPT);
    memset(junk, 'a', sizeof junk);
    write_file(STATE, junk, sizeof junk);
    CHECK_EQ(state_load(STATE, &got, why, sizeof why), STATE_CORRUPT);
}

/* ---- atomic writes with an injected failure ---------------------------- */

static int g_writes;

/* Writes half of the first chunk, then fails like a yanked SD card. */
static ssize_t half_then_fail(int fd, const void *buf, size_t n)
{
    if (g_writes++ == 0)
        return write(fd, buf, n / 2);
    errno = EIO;
    return -1;
}

static void test_atomic_state(void)
{
    char why[160], before[512], after[512];
    CHECK_EQ(state_save(STATE, &SAMPLE), 0);
    read_file(STATE, before, sizeof before);

    struct run_state next = SAMPLE;
    next.running = false;
    next.last_tick = 1;
    g_writes = 0;
    durable_set_write(half_then_fail);
    CHECK_EQ(state_save(STATE, &next), -1);
    durable_set_write(NULL);
    CHECK(g_writes >= 2);  /* it really did fail partway */

    read_file(STATE, after, sizeof after);
    CHECK_STR(after, before);
    CHECK(access(STATE ".tmp", F_OK) != 0);
    struct run_state got;
    CHECK_EQ(state_load(STATE, &got, why, sizeof why), STATE_LOADED);
    CHECK(got.running);
    CHECK_EQ(got.last_tick, SAMPLE.last_tick);
}

#define CONF WORK "/plantsense.conf"

static void test_atomic_config(void)
{
    char why[160];
    struct config cfg = { 90, 420000 }, got;
    struct soil_config soil, sgot;
    config_soil_defaults(&soil);
    soil.dry_raw = 300;
    CHECK_EQ(config_save_all(CONF, &cfg, &soil), CONFIG_OK);

    /* config_save_all (legacy name) and config_save_settings (what
     * production calls) share one atomic writer; inject into both. */
    struct config cfg2 = { 300, 100000 };
    struct soil_config soil2 = soil;
    soil2.dry_raw = 10;
    g_writes = 0;
    durable_set_write(half_then_fail);
    CHECK_EQ(config_save_all(CONF, &cfg2, &soil2), CONFIG_E_IO);
    g_writes = 0;
    CHECK_EQ(config_save_settings(CONF, &cfg2, &soil2, NULL), CONFIG_E_IO);
    durable_set_write(NULL);

    CHECK_EQ(config_load_all(CONF, &got, &sgot, why, sizeof why), CONFIG_OK);
    CHECK_EQ(got.interval_s, 90);
    CHECK_EQ(got.optimal_light, 420000);
    CHECK_EQ(sgot.dry_raw, 300);
    CHECK(access(CONF ".tmp", F_OK) != 0);

    /* And a normal save still goes through afterwards. */
    CHECK_EQ(config_save_all(CONF, &cfg2, &soil2), CONFIG_OK);
    CHECK_EQ(config_load_all(CONF, &got, &sgot, why, sizeof why), CONFIG_OK);
    CHECK_EQ(got.interval_s, 300);
    CHECK_EQ(sgot.dry_raw, 10);
}

/* ---- lock ------------------------------------------------------------- */

static void test_lock(void)
{
    int a = -1, b = -1;
    CHECK_EQ(state_lock(WORK "/plantsense.lock", &a), 0);
    CHECK(a >= 0);
    /* A second open of the same file is a second open file description,
     * so flock conflicts exactly as it would for a second process. */
    CHECK_EQ(state_lock(WORK "/plantsense.lock", &b), 1);
    CHECK_EQ(b, -1);
    CHECK_EQ(state_lock_held(WORK "/plantsense.lock"), 1);
    CHECK(fcntl(a, F_GETFD) & FD_CLOEXEC);  /* children never inherit it */
    state_unlock(&a);
    CHECK_EQ(a, -1);
    CHECK_EQ(state_lock_held(WORK "/plantsense.lock"), 0);
    CHECK_EQ(state_lock(WORK "/plantsense.lock", &b), 0);  /* the probe left no lock behind */
    state_unlock(&b);
    CHECK_EQ(state_lock_held(WORK "/no/such/lock"), 0);
    CHECK_EQ(state_lock(WORK "/no/such/dir/lock", &b), -1);
}

/* ---- partial last line ------------------------------------------------ */

static void test_partial_line(void)
{
    const char *with = "a\nb\n", *without = "a\nb partial";
    char buf[64];
    struct stat s1, s2;

    write_file(WORK "/with.txt", with, strlen(with));
    write_file(WORK "/without.txt", without, strlen(without));
    write_file(WORK "/empty.txt", "", 0);
    CHECK_EQ(stat(WORK "/without.txt", &s1), 0);

    CHECK_EQ(state_ends_with_newline(WORK "/with.txt"), 1);
    CHECK_EQ(state_ends_with_newline(WORK "/without.txt"), 0);
    CHECK_EQ(state_ends_with_newline(WORK "/empty.txt"), -1);
    CHECK_EQ(state_ends_with_newline(WORK "/missing.txt"), -1);

    /* Never modified. */
    read_file(WORK "/with.txt", buf, sizeof buf);
    CHECK_STR(buf, with);
    read_file(WORK "/without.txt", buf, sizeof buf);
    CHECK_STR(buf, without);
    CHECK_EQ(stat(WORK "/without.txt", &s2), 0);
    CHECK_EQ(s1.st_size, s2.st_size);
    CHECK_EQ(s1.st_mtim.tv_sec, s2.st_mtim.tv_sec);
    CHECK_EQ(s1.st_mtim.tv_nsec, s2.st_mtim.tv_nsec);
}

/* ---- clock (fake) ----------------------------------------------------- */

static time_t g_now;
static int g_sleeps;
static int g_catch_up_after;  /* after this many 1 s sleeps NTP fixes it (0: never) */
static time_t g_ntp_time;
static volatile sig_atomic_t g_stop;

static time_t fake_now(void) { return g_now; }

static void fake_sleep(int s)
{
    g_sleeps++;
    g_now += s;
    if (g_catch_up_after && g_sleeps == g_catch_up_after)
        g_now = g_ntp_time;
}

static void test_clock(void)
{
    int64_t behind = -1;

    /* Already fine: no waiting. */
    g_now = T0; g_sleeps = 0; g_catch_up_after = 0;
    CHECK_EQ(clock_wait_sane(T0 - 10, CLOCK_WAIT_MAX_S, fake_now, fake_sleep, &g_stop,
                             &behind), CLOCK_OK);
    CHECK_EQ(g_sleeps, 0);

    /* Behind by a year, NTP fixes it after 7 s. */
    g_now = T0 - 365 * 86400; g_sleeps = 0; g_catch_up_after = 7; g_ntp_time = T0 + 5;
    CHECK_EQ(clock_wait_sane(T0, CLOCK_WAIT_MAX_S, fake_now, fake_sleep, &g_stop, &behind),
             CLOCK_OK);
    CHECK_EQ(g_sleeps, 7);

    /* Still behind after the whole wait. */
    g_now = T0 - 1000; g_sleeps = 0; g_catch_up_after = 0;
    CHECK_EQ(clock_wait_sane(T0, CLOCK_WAIT_MAX_S, fake_now, fake_sleep, &g_stop, &behind),
             CLOCK_BEHIND);
    CHECK_EQ(g_sleeps, CLOCK_WAIT_MAX_S);
    CHECK_EQ(behind, 1000 - CLOCK_WAIT_MAX_S);

    /* The stop flag is honored. */
    g_now = T0 - 1000; g_sleeps = 0; g_stop = 1;
    CHECK_EQ(clock_wait_sane(T0, CLOCK_WAIT_MAX_S, fake_now, fake_sleep, &g_stop, &behind),
             CLOCK_STOPPED);
    CHECK_EQ(g_sleeps, 0);
    g_stop = 0;

    /* Steps between ticks: 60 s interval -> anything over 125 s or negative. */
    CHECK(!clock_stepped(T0, T0 + 60, 60));
    CHECK(!clock_stepped(T0, T0 + 63, 60));  /* capture time on top of the interval */
    CHECK(!clock_stepped(T0, T0 + 2 * 60 + CLOCK_JUMP_SLACK_S, 60));
    CHECK(clock_stepped(T0, T0 + 2 * 60 + CLOCK_JUMP_SLACK_S + 1, 60));
    CHECK(clock_stepped(T0, T0 - 1, 60));
    CHECK(clock_stepped(T0, T0 + 3600, 60));
}

/* ---- stale temp images ------------------------------------------------- */

static void test_cleanup(void)
{
    const char *dir = WORK "/tmpimg";
    mkdir(dir, 0755);
    static const char *const doomed[] = { "plantsense_abc123", "plantsense_XyZ9_q" };
    static const char *const kept[] = {
        "plantsense_fault_camera",  /* the fault flag: wrong length */
        "plantsense_ab12",          /* too short */
        "plantsense_abc1234",       /* too long */
        "plantsensX_abc123",        /* wrong prefix */
        "other_abc123",
        "plantsense.conf",
    };
    char p[256];
    for (size_t i = 0; i < 2; i++) {
        snprintf(p, sizeof p, "%s/%s", dir, doomed[i]);
        write_file(p, "BM", 2);
    }
    for (size_t i = 0; i < sizeof kept / sizeof kept[0]; i++) {
        snprintf(p, sizeof p, "%s/%s", dir, kept[i]);
        write_file(p, "x", 1);
    }
    /* A directory with the right name shape is not a file: kept. */
    snprintf(p, sizeof p, "%s/plantsense_dir123", dir);
    mkdir(p, 0755);

    CHECK_EQ(camera_cleanup_stale(dir), 2);
    for (size_t i = 0; i < 2; i++) {
        snprintf(p, sizeof p, "%s/%s", dir, doomed[i]);
        CHECK(access(p, F_OK) != 0);
    }
    for (size_t i = 0; i < sizeof kept / sizeof kept[0]; i++) {
        snprintf(p, sizeof p, "%s/%s", dir, kept[i]);
        CHECK_EQ(access(p, F_OK), 0);
    }
    snprintf(p, sizeof p, "%s/plantsense_dir123", dir);
    CHECK_EQ(access(p, F_OK), 0);
    CHECK_EQ(camera_cleanup_stale(dir), 0);
    CHECK_EQ(camera_cleanup_stale(WORK "/does_not_exist"), 0);
}

/* ---- fsync per log line ------------------------------------------------ */

static int g_syncs;
static int g_sync_fail;

static int counting_sync(int fd)
{
    (void)fd;
    g_syncs++;
    if (g_sync_fail) {
        errno = EIO;
        return -1;
    }
    return 0;
}

static void test_fsync_count(void)
{
    struct session_log log;
    CHECK_EQ(log_open(&log, WORK "/logs", T0), 0);
    log_set_sync(counting_sync);
    g_syncs = 0;
    g_sync_fail = 0;
    for (int i = 0; i < 5; i++)
        CHECK_EQ(log_write_line(&log, "line"), 0);
    CHECK_EQ(g_syncs, 5);

    /* A failed fsync is reported (1) but the line is still written. */
    g_sync_fail = 1;
    CHECK_EQ(log_write_line(&log, "unsynced"), 1);
    CHECK_EQ(g_syncs, 6);
    g_sync_fail = 0;
    log_set_sync(NULL);
    CHECK_EQ(log_close(&log), 0);

    char buf[256];
    read_file(WORK "/logs/session_20261202_164000.txt", buf, sizeof buf);
    CHECK_STR(buf, "line\nline\nline\nline\nline\nunsynced\n");
}

/* ---- log line formats -------------------------------------------------- */

static void test_formats(void)
{
    char line[LOG_LINE_MAX];
    log_format_event_lost(line, sizeof line, T0, "soil", 3, "no device at 0x36");
    CHECK_STR(line, "2026-12-02T16:40:00 EVENT sensor=soil state=LOST ticks=3"
                    " reason=no device at 0x36");
    log_format_event_recovered(line, sizeof line, T0 + 240, "soil", 240);
    CHECK_STR(line, "2026-12-02T16:44:00 EVENT sensor=soil state=RECOVERED down_for=240s");
    log_format_event_lost(line, sizeof line, T0, "camera", 3, "rpicam-still exited with status 1");
    CHECK_STR(line, "2026-12-02T16:40:00 EVENT sensor=camera state=LOST ticks=3"
                    " reason=rpicam-still exited with status 1");
    log_format_event_clock(line, sizeof line, T0, "BEHIND", 880);
    CHECK_STR(line, "2026-12-02T16:40:00 EVENT clock=BEHIND delta=880");
    log_format_event_clock(line, sizeof line, T0, "STEPPED", -3600);
    CHECK_STR(line, "2026-12-02T16:40:00 EVENT clock=STEPPED delta=-3600");

    log_format_recovery(line, sizeof line, 1796230212, 1796229660,
                        "session_20261202_160000.txt", 552, "restored(2.5h)", false);
    CHECK_STR(line, "2026-12-02T16:50:12 RECOVERY previous run ended uncleanly"
                    " last_tick=2026-12-02T16:41:00 session=session_20261202_160000.txt"
                    " gap=552s light_today=restored(2.5h)");
    log_format_recovery(line, sizeof line, 1796230212, 1796229660,
                        "session_20261202_160000.txt", 552, "reset(date changed)", true);
    CHECK_STR(line, "2026-12-02T16:50:12 RECOVERY previous run ended uncleanly"
                    " last_tick=2026-12-02T16:41:00 session=session_20261202_160000.txt"
                    " gap=552s light_today=reset(date changed) partial_last_line=yes");

    log_format_day_summary(line, sizeof line, T0, 4 * 3600 + 360, 60, false);
    CHECK_STR(line, "2026-12-02T16:40:00 DAY SUMMARY light=4.1h/6.0h NEEDS MORE LIGHT");
    log_format_day_summary(line, sizeof line, T0, 6 * 3600, 60, true);
    CHECK_STR(line, "2026-12-02T16:40:00 DAY SUMMARY light=6.0h/6.0h GOAL MET");
}

int main(void)
{
    setenv("TZ", "UTC", 1);
    tzset();
    if (system("rm -rf " WORK " && mkdir -p " WORK) != 0)
        return 1;

    test_health();
    test_state_roundtrip();
    test_state_bad();
    test_atomic_state();
    test_atomic_config();
    test_lock();
    test_partial_line();
    test_clock();
    test_cleanup();
    test_fsync_count();
    test_formats();
    return test_report("test_fault");
}
