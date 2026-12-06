/*
 * --metrics (phase E2), hardware-free: exact CSV row formats, that turning
 * metrics on leaves the session log and state file byte-identical in both
 * process models, the rows each model writes, and experiments/analyze.py's
 * self-test (known percentiles on synthetic data).
 */
#define _GNU_SOURCE

#include "camera.h"
#include "hub.h"
#include "log.h"
#include "metrics.h"
#include "monitor.h"
#include "sig.h"
#include "soil_i2c.h"
#include "state.h"
#include "test.h"
#include "worker.h"

#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <stdlib.h>
#include <unistd.h>

#define WORK "build/tests/metrics_tmp"
#define T0 ((time_t)1796212800)  /* 2026-12-02T12:00:00 UTC */
#define IVL 60
#define IVL_NS ((int64_t)IVL * NS_PER_S)
#define MS ((int64_t)1000000)
#define TICKS 5

static int count(const char *hay, const char *needle)
{
    int n = 0;
    for (const char *p = hay; (p = strstr(p, needle)) != NULL; p++)
        n++;
    return n;
}

static void slurp(const char *path, char *buf, size_t len)
{
    FILE *f = fopen(path, "r");
    size_t n = f ? fread(buf, 1, len - 1, f) : 0;
    buf[n] = '\0';
    if (f)
        fclose(f);
}

static void test_format(void)
{
    char row[METRICS_LINE_MAX];
    CHECK_EQ(metrics_format_read(row, sizeof row, "multi", "soil", 3, 17, 60000000000,
                                 60000012345, 60200000000, false, 4), (int)strlen(row));
    CHECK_STR(row, "read,multi,soil,3,17,60000000000,60000012345,60200000000,0,4\n");
    metrics_format_read(row, sizeof row, "inproc", "camera", 1, 1, 5, 5, 9, true, 0);
    CHECK_STR(row, "read,inproc,camera,1,1,5,5,9,1,0\n");
    metrics_format_recv(row, sizeof row, "camera", 2, 9, 1000, 1250);
    CHECK_STR(row, "recv,camera,2,9,1000,1250\n");
    metrics_format_tick(row, sizeof row, 42, 123456789, 9, -1, 2, 0);
    CHECK_STR(row, "tick,42,123456789,9,-1,2,0\n");
    metrics_format_tick(row, sizeof row, UINT64_MAX, INT64_MAX, INT64_MIN, -1, UINT32_MAX, 0);
    CHECK_STR(row, "tick,18446744073709551615,9223372036854775807,-9223372036854775808,-1,"
                   "4294967295,0\n");
    char tiny[8];
    CHECK_EQ(metrics_format_recv(tiny, sizeof tiny, "camera", 2, 9, 1000, 1250), -1);

    setenv("TZ", "UTC", 1);
    tzset();
    metrics_default_path(row, sizeof row, T0);
    CHECK_STR(row, "logs/metrics_20261202_120000.csv");

    /* Off: stamps cost nothing and nothing is written anywhere. */
    CHECK_EQ(metrics_role(), METRICS_OFF);
    CHECK_EQ(metrics_stamp(), 0);
    metrics_write("read,should,not,appear\n");
}

/* ---- the same readings with metrics off and on ---------------------------- */

static int g_ticks;
static time_t g_now;

static int ip_camera(fixed4_t *level, int timeout_ms, const volatile sig_atomic_t *abort_flag,
                     char *why, size_t why_len)
{
    (void)timeout_ms;
    (void)abort_flag;
    if (g_ticks++ == 2) {
        snprintf(why, why_len, "rpicam-still exited with status 1");
        return CAM_E_EXIT;
    }
    *level = 612000;
    return CAM_OK;
}

static int ip_soil(bool *id_checked, int32_t dry, int32_t wet, struct soil_i2c_reading *out,
                   char *why, size_t why_len)
{
    (void)id_checked;
    if (g_ticks == 4) {
        snprintf(why, why_len, "no device at 0x36");
        return SOIL_I2C_E_NODEV;
    }
    struct soil_i2c_reading r = { .raw = 1100, .temp_x10 = 215, .temp_ok = true };
    soil_i2c_moisture(r.raw, dry, wet, &r.moisture);
    *out = r;
    return SOIL_I2C_OK;
}

static time_t ip_now(void) { return g_now; }

static void ip_sleep(int s)
{
    g_now += s;
    if (g_ticks >= TICKS)
        raise(SIGTERM);
}

/* The hub's feed: the same readings as datagrams. */
static int64_t g_mono;
static int g_k;       /* next slot to deliver */
static int g_part;    /* 0 soil next, 1 camera next */

static int64_t f_mono(void) { return g_mono; }
static time_t f_now(void) { return T0 + (time_t)(g_mono / NS_PER_S); }

static int f_wait(int64_t deadline)
{
    (void)deadline;
    if (g_k >= TICKS) {
        g_mono = (int64_t)TICKS * IVL_NS;
        raise(SIGTERM);
        return -1;
    }
    g_mono = (int64_t)g_k * IVL_NS + (g_part ? 500 : 200) * MS;
    return 1;
}

static int f_recv(struct ipc_msg *out, enum ipc_check *bad)
{
    (void)bad;
    if (g_k >= TICKS || g_mono < (int64_t)g_k * IVL_NS + (g_part ? 500 : 200) * MS)
        return 0;
    int64_t base = (int64_t)g_k * IVL_NS;
    if (g_part == 0) {
        ipc_msg_init(out, IPC_SENSOR_SOIL, 1, (uint32_t)g_k + 1);
        out->soil_kind = IPC_SOIL_I2C;
        if (g_k == 3) {
            out->status = SOIL_I2C_E_NODEV;
            ipc_set_reason(out, "no device at 0x36");
        } else {
            out->soil_raw = 1100;
            out->temp_x10 = 215;
            out->temp_valid = 1;
            ipc_set_reason(out, "ok");
        }
        out->t_done = base + 200 * MS;
    } else {
        ipc_msg_init(out, IPC_SENSOR_CAMERA, 1, (uint32_t)g_k + 1);
        if (g_k == 2) {
            out->status = CAM_E_EXIT;
            ipc_set_reason(out, "rpicam-still exited with status 1");
        } else {
            out->light = 612000;
            ipc_set_reason(out, "ok");
        }
        out->t_done = base + 450 * MS;
    }
    out->t_sched = base;
    out->t_start = base;
    if (g_part == 1)
        g_k++;
    g_part ^= 1;
    return 1;
}

static const struct hub_io FAKE_IO = { f_mono, f_wait, f_recv };
static const struct config CFG = { IVL, 500000 };
static const struct soil_config SOIL = { SOIL_BACKEND_I2C, 200, 2000, 500000 };
static const struct daylight_config OFF = { false, 0, 0, 60 };

/* One run in a fresh `dir`; metrics into dir/m.csv when `metrics`. */
static void run(const char *dir, bool hub, bool metrics, char *log, size_t log_len, char *st,
                size_t st_len, char *csv, size_t csv_len)
{
    char cmd[256];
    snprintf(cmd, sizeof cmd, "rm -rf %s && mkdir -p %s/tmpimg", dir, dir);
    CHECK_EQ(system(cmd), 0);
    CHECK_EQ(chdir(dir), 0);
    g_ticks = 0;
    g_now = T0;
    g_mono = 0;
    g_k = g_part = 0;
    if (metrics)
        CHECK_EQ(metrics_open("m.csv", hub ? METRICS_HUB : METRICS_INPROC, true), 0);
    struct monitor_state m;
    struct fusion_config fusion = { true };
    monitor_init(&m);
    monitor_set_fusion(&fusion);
    monitor_attach_dry_model(true);
    monitor_attach_explain(true);
    if (hub) {
        hub_attach(&m, &FAKE_IO, f_now, IVL);
    } else {
        const struct monitor_hooks h = { .camera = ip_camera, .soil_i2c = ip_soil,
                                         .now = ip_now, .sleep_s = ip_sleep,
                                         .tmp_dir = "tmpimg" };
        monitor_set_hooks(&h);
    }
    CHECK_EQ(monitor_run(&m, &CFG, &SOIL, &OFF), MONITOR_TERMINATE);
    CHECK_EQ(monitor_close(&m), 0);
    if (hub)
        hub_detach();
    monitor_set_hooks(NULL);
    metrics_close();
    char path[LOG_PATH_MAX];
    CHECK_EQ(log_find_newest(LOG_DIR, path, sizeof path), 0);
    slurp(path, log, log_len);
    slurp(STATE_PATH, st, st_len);
    slurp("m.csv", csv, csv_len);
    CHECK_EQ(chdir(".."), 0);
}

static void test_session_log_untouched(void)
{
    static char log_off[1 << 15], log_on[1 << 15], st_off[4096], st_on[4096];
    static char csv[1 << 15], hub_log[1 << 15], hub_st[4096];

    /* In-process. */
    run("ip_off", false, false, log_off, sizeof log_off, st_off, sizeof st_off, csv, sizeof csv);
    CHECK_STR(csv, "");  /* no file at all */
    CHECK(access("ip_off/m.csv", F_OK) != 0);
    CHECK(access("ip_off/logs", F_OK) == 0);
    run("ip_on", false, true, log_on, sizeof log_on, st_on, sizeof st_on, csv, sizeof csv);
    CHECK(strlen(log_on) > 0);
    CHECK_STR(log_on, log_off);
    CHECK_STR(st_on, st_off);
    CHECK_EQ(count(log_on, "read,"), 0);  /* nothing leaked into the session log */
    CHECK_EQ(count(csv, "\nread,inproc,camera,1,"), TICKS);
    CHECK_EQ(count(csv, "\nread,inproc,soil,1,"), TICKS);
    CHECK_EQ(count(csv, "\ntick,"), TICKS);
    CHECK_EQ(count(csv, "\nrecv,"), 0);
    char cam_err[16];
    snprintf(cam_err, sizeof cam_err, ",0,%d\n", CAM_E_EXIT);
    CHECK_EQ(count(csv, cam_err), 1);    /* camera failure: ok=0 err=CAM_E_EXIT */
    CHECK_EQ(count(csv, ",0,-1\n"), 1);  /* soil failure */
    CHECK_EQ(count(csv, "# start,inproc,"), 1);
    CHECK_EQ(count(csv, "# read,model,sensor,"), 1);

    /* Hub: same readings as datagrams. Metrics on and off, identical logs. */
    run("hub_off", true, false, hub_log, sizeof hub_log, hub_st, sizeof hub_st, csv,
        sizeof csv);
    CHECK_STR(csv, "");
    run("hub_on", true, true, log_on, sizeof log_on, st_on, sizeof st_on, csv, sizeof csv);
    CHECK_STR(log_on, hub_log);
    CHECK_STR(st_on, hub_st);
    CHECK_STR(hub_log, log_off);  /* and the same as in-process (golden) */
    CHECK_EQ(count(csv, "\nrecv,soil,1,"), TICKS);
    CHECK_EQ(count(csv, "\nrecv,camera,1,"), TICKS);
    CHECK_EQ(count(csv, "\ntick,"), TICKS);
    CHECK_EQ(count(csv, "\nread,"), 0);  /* the workers write those, not the hub */
    CHECK_EQ(count(csv, "\ntick,1,500000000,1,1,1,1\n"), 1);
    CHECK_EQ(count(csv, "\ntick,5,240500000000,5,5,1,1\n"), 1);
    CHECK_EQ(count(csv, "\nrecv,camera,1,3,120450000000,120500000000\n"), 1);
}

static void test_analyze_selftest(void)
{
    /* Stdlib-only Python, isolated mode: synthetic data, known percentiles. */
    CHECK_EQ(system("python3 -I experiments/analyze.py --selftest"), 0);
}

int main(void)
{
    char repo[PATH_MAX];
    if (!getcwd(repo, sizeof repo))
        return 1;
    test_format();
    if (system("rm -rf " WORK " && mkdir -p " WORK) != 0 || chdir(WORK) != 0)
        return 1;
    if (sig_install() != 0 || sig_install_reload() != 0)
        return 1;
    fflush(stdout);
    int saved_out = dup(STDOUT_FILENO);
    int devnull = open("/dev/null", O_WRONLY);
    if (saved_out < 0 || devnull < 0 || dup2(devnull, STDOUT_FILENO) < 0)
        return 1;
    close(devnull);
    test_session_log_untouched();
    fflush(stdout);
    if (dup2(saved_out, STDOUT_FILENO) < 0)
        return 1;
    close(saved_out);
    if (chdir(repo) != 0)
        return 1;
    test_analyze_selftest();
    return test_report("test_metrics");
}
