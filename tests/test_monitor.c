/*
 * The real monitor loop (what --monitor runs) with fake camera, soil,
 * clock and sleep hooks. Hardware-free. Runs inside its own work dir
 * because logs/ and state/ are relative to the working directory.
 */
#define _POSIX_C_SOURCE 200809L

#include "camera.h"
#include "log.h"
#include "monitor.h"
#include "sig.h"
#include "state.h"
#include "test.h"

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>

#define WORK "build/tests/monitor_tmp"
#define NOON ((time_t)1796212800)  /* 2026-12-02T12:00:00 UTC */
#define IVL 60

/* ---- fakes ------------------------------------------------------------- */

static time_t g_now;
static int g_ticks;          /* camera calls this run */
static int g_stop_after;     /* raise SIGTERM once this many ticks ran */
static const char *g_cam;    /* per tick: 'o' ok, 'f' fail; past the end: last char */
static const char *g_soil;   /* same, for soil */
static int g_sleeps1;        /* 1 s sleeps (clock wait) */
static int g_catch_up_after; /* after this many 1 s sleeps, jump to g_ntp (0: never) */
static time_t g_ntp;
static int g_jump_tick;      /* after this tick, the clock jumps by g_jump */
static time_t g_jump;
static int g_syncs;
static int g_hup_tick;       /* after this tick, write g_new_conf and send SIGHUP */
static const char *g_new_conf;
static int g_last_sleep;

static char pick(const char *plan, int i)
{
    size_t n = strlen(plan);
    return plan[(size_t)i < n ? (size_t)i : n - 1];
}

static int fake_camera(fixed4_t *level, int timeout_ms,
                       const volatile sig_atomic_t *abort_flag, char *why, size_t why_len)
{
    (void)timeout_ms;
    (void)abort_flag;
    int i = g_ticks++;
    if (pick(g_cam, i) == 'o') {
        *level = 600000;  /* 60.0000: bright against optimal 50 */
        snprintf(why, why_len, "ok");
        return CAM_OK;
    }
    snprintf(why, why_len, "rpicam-still exited with status 1");
    return CAM_E_EXIT;
}

static int fake_soil(bool *id_checked, int32_t dry, int32_t wet,
                     struct soil_i2c_reading *out, char *why, size_t why_len)
{
    (void)dry;
    (void)wet;
    if (pick(g_soil, g_ticks - 1) == 'o') {
        *id_checked = true;
        *out = (struct soil_i2c_reading){ .raw = 1100, .moisture = 500000,
                                          .temp_x10 = 215, .temp_ok = true };
        return SOIL_I2C_OK;
    }
    *id_checked = false;
    snprintf(why, why_len, "no device at 0x36");
    return SOIL_I2C_E_NODEV;
}

static time_t fake_now(void) { return g_now; }

static void fake_sleep(int s)
{
    if (s == 1 && g_ticks == 0) {  /* the start-up clock wait */
        g_now += 1;
        if (g_catch_up_after && ++g_sleeps1 == g_catch_up_after)
            g_now = g_ntp;
        return;
    }
    g_now += s;
    g_last_sleep = s;
    if (g_hup_tick && g_ticks == g_hup_tick) {
        FILE *f = fopen("plantsense.conf", "w");
        if (f) {
            fputs(g_new_conf, f);
            fclose(f);
        }
        raise(SIGHUP);  /* what `systemctl --user reload plantsense` sends */
    }
    if (g_jump_tick && g_ticks == g_jump_tick)
        g_now += g_jump;
    if (g_ticks >= g_stop_after)
        raise(SIGTERM);  /* handled by sig.c: only sets the flag */
}

static int counting_sync(int fd)
{
    (void)fd;
    g_syncs++;
    return 0;
}

static const struct monitor_hooks HOOKS = { fake_camera, fake_soil, fake_now, fake_sleep,
                                            "tmpimg" };
static const struct config CFG = { IVL, 500000 };
static const struct soil_config SOIL = { SOIL_BACKEND_I2C, 200, 2000, 500000 };
static const struct daylight_config OFF = { false, 0, 0, 60 };
static const struct daylight_config DAY = { true, 7 * 60, 17 * 60, 60 };

/* One process lifetime: init, run until g_stop_after ticks, close. */
static enum monitor_result run(int ticks, const struct daylight_config *day,
                               const char *cam, const char *soil)
{
    struct monitor_state m;
    g_ticks = 0;
    g_sleeps1 = 0;
    g_stop_after = ticks;
    g_cam = cam;
    g_soil = soil;
    monitor_init(&m);
    enum monitor_result r = monitor_run(&m, &CFG, &SOIL, day);
    CHECK_EQ(monitor_close(&m), 0);
    g_now += 3600;  /* next run gets a different session file name */
    return r;
}

/* ---- helpers ----------------------------------------------------------- */

static char g_buf[1 << 16];

static const char *newest_log(void)
{
    static char path[LOG_PATH_MAX];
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

static void reset_dirs(void)
{
    CHECK_EQ(system("rm -rf logs state tmpimg && mkdir tmpimg"), 0);
}

static struct run_state load(void)
{
    struct run_state st = { 0 };
    char why[160];
    CHECK_EQ(state_load(STATE_PATH, &st, why, sizeof why), STATE_LOADED);
    return st;
}

/* ---- tests ------------------------------------------------------------- */

/* The headline: 12 camera failures in a row, the loop never gives up. */
static void test_camera_never_gives_up(void)
{
    reset_dirs();
    g_now = NOON;
    g_syncs = 0;
    log_set_sync(counting_sync);
    CHECK_EQ(run(12, &OFF, "f", "o"), MONITOR_TERMINATE);
    log_set_sync(NULL);
    CHECK_EQ(g_ticks, 12);

    const char *log = newest_log();
    CHECK_EQ(count(log, "ERROR capture failed: rpicam-still exited with status 1"), 12);
    CHECK_EQ(count(log, "EVENT sensor=camera state=LOST"), 1);
    CHECK_EQ(count(log, "2026-12-02T12:02:00 EVENT sensor=camera state=LOST ticks=3"
                        " reason=rpicam-still exited with status 1\n"), 1);
    CHECK_EQ(count(log, "RECOVERED"), 0);
    CHECK_EQ(count(log, "sensor=soil"), 0);
    CHECK_EQ(count(log, " soil=50.0000 raw=1100 temp=21.5 SOIL OK"), 12);
    CHECK_EQ(count(log, "RECOVERY"), 0);  /* first run: no state file */
    CHECK_EQ(count(log, "\n"), 13);
    CHECK_EQ(g_syncs, 13);  /* exactly one fsync per log line */

    struct sensor_health cam, soil;
    monitor_health(&cam, &soil);
    CHECK_EQ(cam.state, SENSOR_LOST);
    CHECK_EQ(soil.state, SENSOR_OK);

    struct run_state st = load();
    CHECK(!st.running);  /* clean SIGTERM stop */
}

/* Both LOST at once, then both come back: one LOST + one RECOVERED each. */
static void test_both_lost_and_recover(void)
{
    reset_dirs();
    g_now = NOON;
    CHECK_EQ(run(9, &OFF, "ffffffooo", "fffffffoo"), MONITOR_TERMINATE);
    CHECK_EQ(g_ticks, 9);
    const char *log = newest_log();
    CHECK_EQ(count(log, "EVENT sensor=camera state=LOST"), 1);
    CHECK_EQ(count(log, "EVENT sensor=soil state=LOST ticks=3 reason=no device at 0x36"), 1);
    /* LOST at tick 3 (12:02), first success at tick 7 (12:06) / tick 8 (12:07). */
    CHECK_EQ(count(log, "2026-12-02T12:06:00 EVENT sensor=camera state=RECOVERED"
                        " down_for=240s\n"), 1);
    CHECK_EQ(count(log, "2026-12-02T12:07:00 EVENT sensor=soil state=RECOVERED"
                        " down_for=300s\n"), 1);
    CHECK_EQ(count(log, "soil=ERROR(no device at 0x36)"), 7);
    CHECK_EQ(count(log, "\n"), 9 + 4);
}

/* Unclean previous run -> RECOVERY first line; the old file is untouched. */
static void test_unclean_detection(void)
{
    reset_dirs();
    mkdir("logs", 0755);
    mkdir("state", 0755);
    const char *old = "2026-12-02T11:00:00 level=1.0000 avg=1.0000 NEEDS MORE LIGHT\n"
                      "2026-12-02T11:01:00 level=1.00";  /* cut off by the power cut */
    FILE *f = fopen("logs/session_20261202_110000.txt", "w");
    CHECK(f != NULL);
    if (f) {
        fputs(old, f);
        fclose(f);
    }
    struct run_state crashed = { .running = true, .last_tick = NOON - 552,
                                 .session = "session_20261202_110000.txt" };
    CHECK_EQ(state_save(STATE_PATH, &crashed), 0);

    g_now = NOON;
    CHECK_EQ(run(1, &OFF, "o", "o"), MONITOR_TERMINATE);
    const char *log = newest_log();
    const char *first = "2026-12-02T12:00:00 RECOVERY previous run ended uncleanly"
                        " last_tick=2026-12-02T11:50:48 session=session_20261202_110000.txt"
                        " gap=552s light_today=reset(day/night mode off)"
                        " partial_last_line=yes\n";
    CHECK(strncmp(log, first, strlen(first)) == 0);
    CHECK_EQ(count(log, "RECOVERY"), 1);

    char buf[256] = "";
    f = fopen("logs/session_20261202_110000.txt", "r");
    if (f) {
        buf[fread(buf, 1, sizeof buf - 1, f)] = '\0';
        fclose(f);
    }
    CHECK_STR(buf, old);  /* never modified */
    CHECK(!load().running);  /* that run stopped cleanly */

    /* running=0 -> no RECOVERY line. */
    run(1, &OFF, "o", "o");
    CHECK_EQ(count(newest_log(), "RECOVERY"), 0);

    /* Previous file ended cleanly -> no partial_last_line field. */
    char newest[LOG_PATH_MAX];
    CHECK_EQ(log_find_newest(LOG_DIR, newest, sizeof newest), 0);
    crashed.last_tick = g_now - 10;
    snprintf(crashed.session, sizeof crashed.session, "%s", strrchr(newest, '/') + 1);
    CHECK_EQ(state_save(STATE_PATH, &crashed), 0);
    run(1, &OFF, "o", "o");
    const char *l2 = newest_log();
    CHECK_EQ(count(l2, "RECOVERY previous run ended uncleanly"), 1);
    CHECK_EQ(count(l2, "partial_last_line"), 0);

    /* A corrupt state file is logged, never crashes, and gives no RECOVERY. */
    f = fopen(STATE_PATH, "w");
    if (f) {
        fputs("running=1\nlast_ti", f);
        fclose(f);
    }
    CHECK_EQ(run(1, &OFF, "o", "o"), MONITOR_TERMINATE);
    const char *l3 = newest_log();
    CHECK_EQ(count(l3, "RECOVERY"), 0);
    CHECK_EQ(count(l3, "WARNING state unknown: state/state.txt line 2: truncated"), 1);
    CHECK(!load().running);
}

/* light_today restore: date match + sane clock only. */
static void test_light_restore(void)
{
    struct run_state saved = { .running = true, .session = "session_20261202_110000.txt",
                               .light_date = 20261202, .light_today_s = 9000 };

    /* Same date, clock fine: restored, and the next bright tick adds to it. */
    reset_dirs();
    mkdir("state", 0755);
    saved.last_tick = NOON - 600;
    CHECK_EQ(state_save(STATE_PATH, &saved), 0);
    g_now = NOON;
    run(1, &DAY, "o", "o");
    const char *log = newest_log();
    CHECK_EQ(count(log, "light_today=restored(2.5h)\n"), 1);
    CHECK_EQ(count(log, " now=BRIGHT light_today=2.5h/6.0h"), 1);
    CHECK_EQ(load().light_today_s, 9000 + IVL);

    /* Different date: reset. */
    reset_dirs();
    mkdir("state", 0755);
    saved.light_date = 20261201;
    CHECK_EQ(state_save(STATE_PATH, &saved), 0);
    g_now = NOON;
    run(1, &DAY, "o", "o");
    log = newest_log();
    CHECK_EQ(count(log, "light_today=reset(date changed)\n"), 1);
    CHECK_EQ(count(log, " now=BRIGHT light_today=0.0h/6.0h"), 1);
    CHECK_EQ(load().light_today_s, IVL);

    /* Clock behind and never catches up: waits CLOCK_WAIT_MAX_S, then reset. */
    reset_dirs();
    mkdir("state", 0755);
    saved.light_date = 20261202;
    saved.last_tick = NOON + 1000;
    CHECK_EQ(state_save(STATE_PATH, &saved), 0);
    g_now = NOON;
    g_catch_up_after = 0;
    run(1, &DAY, "o", "o");  /* 120 fake 1 s sleeps: the BEHIND line says 12:02:00 */
    log = newest_log();
    CHECK_EQ(count(log, "light_today=reset(clock behind)\n"), 1);
    CHECK_EQ(count(log, "2026-12-02T12:02:00 EVENT clock=BEHIND delta=880\n"), 1);
    CHECK_EQ(count(log, " light_today=0.0h/6.0h"), 1);

    /* Clock behind but NTP catches up within the wait: restored. */
    reset_dirs();
    mkdir("state", 0755);
    saved.last_tick = NOON + 30;
    CHECK_EQ(state_save(STATE_PATH, &saved), 0);
    g_now = NOON - 86400 * 365;  /* booted with a stale clock */
    g_catch_up_after = 5;
    g_ntp = NOON + 40;
    run(1, &DAY, "o", "o");
    CHECK_EQ(g_sleeps1, 5);
    g_catch_up_after = 0;
    log = newest_log();
    CHECK_EQ(count(log, "light_today=restored(2.5h)\n"), 1);
    CHECK_EQ(count(log, "clock=BEHIND"), 0);
}

static void test_clock_stepped(void)
{
    reset_dirs();
    g_now = NOON;
    g_jump_tick = 3;
    g_jump = 3600;  /* NTP steps the clock forward an hour after tick 3 */
    CHECK_EQ(run(6, &OFF, "o", "o"), MONITOR_TERMINATE);
    g_jump_tick = 0;
    const char *log = newest_log();
    CHECK_EQ(count(log, "EVENT clock=STEPPED"), 1);
    CHECK_EQ(count(log, "2026-12-02T13:03:00 EVENT clock=STEPPED delta=3660\n"), 1);

    reset_dirs();
    g_now = NOON;
    g_jump_tick = 2;
    g_jump = -600;  /* backwards */
    run(4, &OFF, "o", "o");
    g_jump_tick = 0;
    CHECK_EQ(count(newest_log(), "EVENT clock=STEPPED delta=-540\n"), 1);
}

/* Live reload: settings change mid-run without a restart or a new session. */
static void test_reload(void)
{
    reset_dirs();
    unlink("plantsense.conf");
    g_now = NOON;
    g_hup_tick = 2;
    g_new_conf = "interval_seconds=300\noptimal_light=70\n";
    CHECK_EQ(run(4, &OFF, "o", "o"), MONITOR_TERMINATE);
    CHECK_EQ(g_last_sleep, 300);  /* the new interval took effect */
    const char *log = newest_log();
    CHECK_EQ(count(log, "2026-12-02T12:02:00 CONFIG reloaded interval=300 optimal=70.0000"
                        " soil_backend=i2c day=off\n"), 1);
    /* Readings are 60. Before: optimal 50 -> too bright. After: 70 -> too dim. */
    CHECK_EQ(count(log, "NEEDS LESS LIGHT"), 2);
    CHECK_EQ(count(log, "NEEDS MORE LIGHT"), 2);
    CHECK_EQ(count(log, "\n"), 5);                 /* same session file throughout */

    /* A broken file is logged and ignored; monitoring carries on. */
    reset_dirs();
    g_now = NOON;
    g_new_conf = "interval_seconds=banana\n";
    CHECK_EQ(run(3, &OFF, "o", "o"), MONITOR_TERMINATE);
    CHECK_EQ(g_last_sleep, IVL);
    CHECK_EQ(count(newest_log(), "CONFIG reload failed: line 1: bad value for"
                                 " interval_seconds; keeping previous settings\n"), 1);
    CHECK_EQ(g_ticks, 3);
    g_hup_tick = 0;
    unlink("plantsense.conf");
}

/* The status keys the menu shows are kept current every tick. */
static void test_status_keys(void)
{
    reset_dirs();
    g_now = NOON;
    run(4, &OFF, "f", "o");
    struct run_state st = load();
    CHECK_EQ(st.started, NOON);
    CHECK(st.camera_lost);
    CHECK(!st.soil_lost);
}

static void test_stale_cleanup_and_lock(void)
{
    reset_dirs();
    FILE *f;
    if ((f = fopen("tmpimg/plantsense_abc123", "w")))
        fclose(f);
    if ((f = fopen("tmpimg/plantsense_fault_camera", "w")))
        fclose(f);
    g_now = NOON;
    run(1, &OFF, "o", "o");
    CHECK_EQ(count(newest_log(), "CLEANUP removed 1 stale temp image(s) from tmpimg\n"), 1);
    CHECK(access("tmpimg/plantsense_abc123", F_OK) != 0);
    CHECK_EQ(access("tmpimg/plantsense_fault_camera", F_OK), 0);

    /* Someone else holds the lock: refuse, write nothing. */
    int other = -1;
    CHECK_EQ(state_lock(LOCK_PATH, &other), 0);
    struct monitor_state m;
    monitor_init(&m);
    g_ticks = 0;
    CHECK_EQ(monitor_run(&m, &CFG, &SOIL, &OFF), MONITOR_E_LOCKED);
    CHECK_EQ(g_ticks, 0);
    monitor_close(&m);
    state_unlock(&other);
}

int main(void)
{
    setenv("TZ", "UTC", 1);
    tzset();
    if (system("rm -rf " WORK " && mkdir -p " WORK) != 0 || chdir(WORK) != 0)
        return 1;
    if (sig_install() != 0 || sig_install_reload() != 0)
        return 1;
    /* The loop echoes every line to stdout; keep the test output readable. */
    fflush(stdout);
    int saved_out = dup(STDOUT_FILENO);
    int devnull = open("/dev/null", O_WRONLY);
    if (saved_out < 0 || devnull < 0 || dup2(devnull, STDOUT_FILENO) < 0)
        return 1;
    close(devnull);
    monitor_set_hooks(&HOOKS);

    test_camera_never_gives_up();
    test_both_lost_and_recover();
    test_unclean_detection();
    test_light_restore();
    test_clock_stepped();
    test_reload();
    test_status_keys();
    test_stale_cleanup_and_lock();

    monitor_set_hooks(NULL);
    fflush(stdout);
    if (dup2(saved_out, STDOUT_FILENO) < 0)
        return 1;
    close(saved_out);
    return test_report("test_monitor");
}
