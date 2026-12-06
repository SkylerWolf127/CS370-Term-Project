/*
 * Mechanism E hub, hardware-free: the reading cache, the tick rule, and
 * the real monitor loop driven through the hub's cache-backed hooks from a
 * scripted datagram feed and a fake clock. The golden test runs the same
 * readings through the in-process loop and through the hub and requires
 * byte-identical session logs and state files.
 */
#define _GNU_SOURCE

#include "camera.h"
#include "hub.h"
#include "log.h"
#include "monitor.h"
#include "sig.h"
#include "soil.h"
#include "soil_i2c.h"
#include "state.h"
#include "test.h"
#include "worker.h"

#include <fcntl.h>
#include <signal.h>
#include <stdlib.h>
#include <unistd.h>

#define WORK "build/tests/hub_tmp"
#define T0 ((time_t)1796230680)  /* 2026-12-02T16:58:00 UTC */
#define IVL 60
#define IVL_NS ((int64_t)IVL * NS_PER_S)
#define MS ((int64_t)1000000)

/* ---- cache and tick rule ----------------------------------------------- */

static struct ipc_msg msg(enum ipc_sensor s, uint32_t inc, uint32_t seq, int64_t t_sched,
                          int64_t t_done)
{
    struct ipc_msg m;
    ipc_msg_init(&m, s, inc, seq);
    m.t_sched = t_sched;
    m.t_start = t_sched;
    m.t_done = t_done;
    if (s == IPC_SENSOR_SOIL) {
        m.soil_kind = IPC_SOIL_I2C;
        m.soil_raw = 1000 + (int32_t)seq;
    } else {
        m.light = 500000;
    }
    ipc_set_reason(&m, "ok");
    return m;
}

static void test_cache(void)
{
    struct hub_cache c;
    struct ipc_msg m, out;
    char why[160];
    const int64_t AGE = READING_MAX_AGE_S(IVL) * NS_PER_S;
    hub_cache_init(&c);

    CHECK_EQ(hub_cache_take(&c, IPC_SENSOR_SOIL, 0, AGE, &out, why, sizeof why), -1);
    CHECK_STR(why, "no reading from soil worker yet");

    /* Consume once. */
    m = msg(IPC_SENSOR_SOIL, 1, 1, 0, 200 * MS);
    CHECK(!hub_cache_put(&c, &m, 210 * MS));
    CHECK_EQ(hub_cache_take(&c, IPC_SENSOR_SOIL, NS_PER_S, AGE, &out, why, sizeof why), 0);
    CHECK_EQ(out.seq, 1);
    CHECK_EQ(hub_cache_take(&c, IPC_SENSOR_SOIL, 95 * NS_PER_S, AGE, &out, why, sizeof why), -1);
    CHECK_STR(why, "no new reading from soil worker (last seen 94s ago)");

    /* Newest wins; the replaced one counts as superseded. */
    m = msg(IPC_SENSOR_SOIL, 1, 2, IVL_NS, IVL_NS + 200 * MS);
    hub_cache_put(&c, &m, IVL_NS + 200 * MS);
    m = msg(IPC_SENSOR_SOIL, 1, 3, 2 * IVL_NS, 2 * IVL_NS + 200 * MS);
    hub_cache_put(&c, &m, 2 * IVL_NS + 200 * MS);
    CHECK_EQ(c.slot[IPC_SENSOR_SOIL].superseded, 1);
    CHECK_EQ(c.slot[IPC_SENSOR_SOIL].received, 3);
    CHECK_EQ(hub_cache_take(&c, IPC_SENSOR_SOIL, 2 * IVL_NS + NS_PER_S, AGE, &out, why,
                            sizeof why), 0);
    CHECK_EQ(out.seq, 3);

    /* Age limit: 2 x interval + 10 s since the worker finished it. */
    m = msg(IPC_SENSOR_CAMERA, 1, 1, 0, NS_PER_S);
    hub_cache_put(&c, &m, NS_PER_S);
    CHECK_EQ(hub_cache_take(&c, IPC_SENSOR_CAMERA, NS_PER_S + AGE + 1, AGE, &out, why,
                            sizeof why), -1);
    CHECK_STR(why, "no new reading from camera worker (last seen 130s ago)");
    /* ...and a too-old reading is gone for good, not saved for later. */
    CHECK(!c.slot[IPC_SENSOR_CAMERA].fresh);
    m = msg(IPC_SENSOR_CAMERA, 1, 2, 0, NS_PER_S);
    hub_cache_put(&c, &m, NS_PER_S);
    CHECK_EQ(hub_cache_take(&c, IPC_SENSOR_CAMERA, NS_PER_S + AGE, AGE, &out, why,
                            sizeof why), 0);  /* exactly at the limit is fine */

    /* A new incarnation means the worker restarted; first sight does not. */
    hub_cache_init(&c);
    m = msg(IPC_SENSOR_SOIL, 3, 1, 0, 1);
    CHECK(!hub_cache_put(&c, &m, 1));
    m = msg(IPC_SENSOR_SOIL, 3, 2, 0, 1);
    CHECK(!hub_cache_put(&c, &m, 1));
    m = msg(IPC_SENSOR_SOIL, 4, 1, 0, 1);
    CHECK(hub_cache_put(&c, &m, 1));
    m = msg(IPC_SENSOR_CAMERA, 9, 1, 0, 1);   /* sensors are independent */
    CHECK(!hub_cache_put(&c, &m, 1));
}

static void test_tick_rule(void)
{
    struct hub_cache c;
    struct hub_timing t;
    int64_t wake = 0;
    hub_cache_init(&c);
    hub_timing_set(&t, IVL);
    t.last_tick = 0;
    const int64_t GRACE = TICK_GRACE_S * NS_PER_S;

    /* Nothing arrives: no tick before last + interval + grace, one then. */
    CHECK(!hub_tick_due(&c, &t, IVL_NS, &wake));
    CHECK_EQ(wake, IVL_NS + GRACE);
    CHECK(hub_tick_due(&c, &t, IVL_NS + GRACE, &wake));  /* a dead camera still ticks */

    /* Camera and the same slot's soil reading: tick at once. */
    struct ipc_msg s = msg(IPC_SENSOR_SOIL, 1, 1, IVL_NS, IVL_NS + 200 * MS);
    struct ipc_msg k = msg(IPC_SENSOR_CAMERA, 1, 1, IVL_NS, IVL_NS + 2 * NS_PER_S);
    hub_cache_put(&c, &s, IVL_NS + 200 * MS);
    hub_cache_put(&c, &k, IVL_NS + 2 * NS_PER_S);
    CHECK(hub_tick_due(&c, &t, IVL_NS + 2 * NS_PER_S, &wake));

    /* Camera first (a fast failure, say), soil alive but not here yet:
     * wait for it, at most until the slot's grace runs out. */
    hub_cache_init(&c);
    s = msg(IPC_SENSOR_SOIL, 1, 1, 0, 200 * MS);
    hub_cache_put(&c, &s, 200 * MS);
    char why[160];
    struct ipc_msg out;
    hub_cache_take(&c, IPC_SENSOR_SOIL, NS_PER_S, IVL_NS * 3, &out, why, sizeof why);
    k = msg(IPC_SENSOR_CAMERA, 1, 2, IVL_NS, IVL_NS + 10 * MS);
    hub_cache_put(&c, &k, IVL_NS + 10 * MS);
    CHECK(!hub_tick_due(&c, &t, IVL_NS + 10 * MS, &wake));
    CHECK_EQ(wake, IVL_NS + GRACE);
    CHECK(hub_tick_due(&c, &t, IVL_NS + GRACE, &wake));
    s = msg(IPC_SENSOR_SOIL, 1, 2, IVL_NS, IVL_NS + 200 * MS);
    hub_cache_put(&c, &s, IVL_NS + 200 * MS);
    CHECK(hub_tick_due(&c, &t, IVL_NS + 200 * MS, &wake));  /* arrived: no more waiting */

    /* Camera arrives and the soil worker has been silent too long: don't wait. */
    hub_cache_init(&c);
    s = msg(IPC_SENSOR_SOIL, 1, 1, 0, 200 * MS);
    hub_cache_put(&c, &s, 200 * MS);
    hub_cache_take(&c, IPC_SENSOR_SOIL, NS_PER_S, IVL_NS * 3, &out, why, sizeof why);
    int64_t late = 200 * MS + t.max_age_ns + NS_PER_S;
    k = msg(IPC_SENSOR_CAMERA, 1, 1, late, late);
    hub_cache_put(&c, &k, late);
    CHECK(hub_tick_due(&c, &t, late, &wake));
}

/* ---- scripted runs of the real loop ------------------------------------ */

/* One slot of the script: what each sensor read. */
struct slot {
    int cam_status;
    fixed4_t level;
    const char *cam_why;
    int soil_status;      /* soil_i2c_status, or soil_status for GPIO */
    int32_t raw;          /* i2c count, or GPIO raw bit */
    int32_t temp_x10;
    bool temp_ok;
    const char *soil_why;
};

/* ok, soil error, camera error, night (sunset 17:00), watering jump */
static const struct slot SCRIPT[] = {
    { CAM_OK, 612000, "ok", SOIL_I2C_OK, 1100, 215, true, "ok" },
    { CAM_OK, 598000, "ok", SOIL_I2C_E_NODEV, 0, 0, false, "no device at 0x36" },
    { CAM_E_EXIT, 0, "rpicam-still exited with status 1", SOIL_I2C_OK, 1090, 0, false, "ok" },
    { CAM_OK, 21000, "ok", SOIL_I2C_OK, 1080, 214, true, "ok" },
    { CAM_OK, 20000, "ok", SOIL_I2C_OK, 1900, 213, true, "ok" },
    { CAM_OK, 19000, "ok", SOIL_I2C_OK, 1890, 213, true, "ok" },
};
#define NSLOTS ((int)(sizeof SCRIPT / sizeof SCRIPT[0]))

static const struct slot GPIO_SCRIPT[] = {
    { CAM_OK, 612000, "ok", SOIL_OK, SOIL_RAW_DRY, 0, false, "ok" },
    { CAM_OK, 612000, "ok", SOIL_E_TIMEOUT, 0, 0, false, "gpioget timeout" },
    { CAM_E_TIMEOUT, 0, "rpicam-still timed out after 15000 ms", SOIL_OK, SOIL_RAW_WET, 0,
      false, "ok" },
    { CAM_OK, 21000, "ok", SOIL_OK, SOIL_RAW_WET, 0, false, "ok" },
};

static const struct config CFG = { IVL, 500000 };
static const struct soil_config SOIL_I2C = { SOIL_BACKEND_I2C, 200, 2000, 500000 };
static const struct soil_config SOIL_GPIO = { SOIL_BACKEND_GPIO, 200, 2000, 500000 };
static const struct daylight_config DAY = { true, 7 * 60, 17 * 60, 60 };

static const struct slot *g_script;
static int g_nslots;
static int g_ticks;
static time_t g_now;

/* In-process fakes: the drivers return the script directly. */
static int ip_camera(fixed4_t *level, int timeout_ms, const volatile sig_atomic_t *abort_flag,
                     char *why, size_t why_len)
{
    (void)timeout_ms;
    (void)abort_flag;
    const struct slot *s = &g_script[g_ticks++];
    snprintf(why, why_len, "%s", s->cam_why);
    if (s->cam_status == CAM_OK)
        *level = s->level;
    return s->cam_status;
}

static int ip_soil(bool *id_checked, int32_t dry, int32_t wet, struct soil_i2c_reading *out,
                   char *why, size_t why_len)
{
    const struct slot *s = &g_script[g_ticks - 1];
    *id_checked = s->soil_status == SOIL_I2C_OK;
    if (s->soil_status != SOIL_I2C_OK) {
        snprintf(why, why_len, "%s", s->soil_why);
        return s->soil_status;
    }
    struct soil_i2c_reading r = { .raw = s->raw };  /* what soil_i2c_read builds */
    soil_i2c_moisture(r.raw, dry, wet, &r.moisture);
    if (s->temp_ok) {
        r.temp_x10 = s->temp_x10;
        r.temp_ok = true;
    }
    *out = r;
    return SOIL_I2C_OK;
}

static int ip_gpio(soil_state_t *out)
{
    const struct slot *s = &g_script[g_ticks - 1];
    if (s->soil_status != SOIL_OK)
        return s->soil_status;
    *out = s->raw == SOIL_RAW_DRY ? SOIL_DRY : SOIL_WET;
    return SOIL_OK;
}

static time_t ip_now(void) { return g_now; }

static void ip_sleep(int s)
{
    g_now += s;
    if (g_ticks >= g_nslots)
        raise(SIGTERM);  /* handled by sig.c: only sets the flag */
}

/* Hub fakes: a datagram feed on a fake monotonic clock. Wall time follows it. */
struct ev {
    int64_t at;
    int kind;  /* 1 message, 2 malformed datagram */
    struct ipc_msg m;
};
static struct ev g_ev[128];
static int g_nev, g_iev;
static int64_t g_mono, g_end;

static int64_t f_mono(void) { return g_mono; }
static time_t f_now(void) { return T0 + (time_t)(g_mono / NS_PER_S); }

static int f_wait(int64_t deadline)
{
    if (g_iev < g_nev && g_ev[g_iev].at <= deadline) {
        if (g_ev[g_iev].at > g_mono)
            g_mono = g_ev[g_iev].at;
        return 1;
    }
    if (g_iev < g_nev || deadline <= g_end) {
        g_mono = deadline;
        return 0;
    }
    g_mono = g_end;  /* script over: stop, like systemctl stop */
    raise(SIGTERM);
    return -1;
}

static int f_recv(struct ipc_msg *out, enum ipc_check *bad)
{
    if (g_iev >= g_nev || g_ev[g_iev].at > g_mono)
        return 0;
    const struct ev *e = &g_ev[g_iev++];
    if (e->kind == 2) {
        *bad = IPC_E_SIZE;
        return 2;
    }
    *out = e->m;
    return 1;
}

static const struct hub_io FAKE_IO = { f_mono, f_wait, f_recv };

static void add_ev(int64_t at, int kind, const struct ipc_msg *m)
{
    if (g_nev >= (int)(sizeof g_ev / sizeof g_ev[0]))
        return;
    g_ev[g_nev].at = at;
    g_ev[g_nev].kind = kind;
    if (m)
        g_ev[g_nev].m = *m;
    g_nev++;
}

/* What the workers would send for slot k: soil at +0.2 s, camera at +0.5 s
 * (so the tick's wall-clock second is the slot's, as in-process). */
static void add_slot(int k, const struct slot *s, bool gpio, uint32_t soil_inc, bool camera,
                     bool soil)
{
    int64_t base = (int64_t)k * IVL_NS;
    struct ipc_msg m;
    if (soil) {
        ipc_msg_init(&m, IPC_SENSOR_SOIL, soil_inc, (uint32_t)k + 1);
        m.t_sched = base;
        m.t_start = base + 100 * MS;
        m.t_done = base + 200 * MS;
        m.soil_kind = gpio ? IPC_SOIL_GPIO : IPC_SOIL_I2C;
        m.status = s->soil_status;
        if (s->soil_status == 0) {
            m.soil_raw = s->raw;
            m.temp_valid = s->temp_ok;
            m.temp_x10 = s->temp_ok ? s->temp_x10 : 0;
        }
        ipc_set_reason(&m, s->soil_why);
        add_ev(base + 200 * MS, 1, &m);
    }
    if (camera) {
        ipc_msg_init(&m, IPC_SENSOR_CAMERA, 1, (uint32_t)k + 1);
        m.t_sched = base;
        m.t_start = base + 1 * MS;
        m.t_done = base + 450 * MS;
        m.status = s->cam_status;
        m.light = s->cam_status == CAM_OK ? s->level : 0;
        ipc_set_reason(&m, s->cam_why);
        add_ev(base + 500 * MS, 1, &m);
    }
}

static char g_log[1 << 16], g_state[4096];

static void slurp(const char *path, char *buf, size_t len)
{
    FILE *f = fopen(path, "r");
    size_t n = f ? fread(buf, 1, len - 1, f) : 0;
    buf[n] = '\0';
    if (f)
        fclose(f);
}

/* Fresh dirs, the production attachments, one monitor_run, then the outputs. */
static enum monitor_result run_loop(const char *dir, const struct soil_config *soil,
                                    bool hub, char *log, size_t log_len, char *st,
                                    size_t st_len)
{
    char cmd[256];
    snprintf(cmd, sizeof cmd, "rm -rf %s && mkdir -p %s/tmpimg", dir, dir);
    CHECK_EQ(system(cmd), 0);
    CHECK_EQ(chdir(dir), 0);
    struct monitor_state m;
    struct fusion_config fusion = { true };
    monitor_init(&m);
    monitor_set_fusion(&fusion);   /* as main.c does */
    monitor_attach_dry_model(true);
    monitor_attach_explain(true);
    if (hub) {
        hub_attach(&m, &FAKE_IO, f_now, CFG.interval_s);
    } else {
        const struct monitor_hooks h = { .camera = ip_camera, .soil_i2c = ip_soil,
                                         .now = ip_now, .sleep_s = ip_sleep,
                                         .tmp_dir = "tmpimg" };
        monitor_set_hooks(&h);
        monitor_set_soil_gpio(ip_gpio);
    }
    enum monitor_result r = monitor_run(&m, &CFG, soil, &DAY);
    CHECK_EQ(monitor_close(&m), 0);
    if (hub)
        hub_detach();
    monitor_set_hooks(NULL);
    monitor_set_soil_gpio(NULL);
    char path[LOG_PATH_MAX];
    CHECK_EQ(log_find_newest(LOG_DIR, path, sizeof path), 0);
    slurp(path, log, log_len);
    slurp(STATE_PATH, st, st_len);
    CHECK_EQ(chdir(".."), 0);
    return r;
}

static void start_script(const struct slot *script, int n)
{
    g_script = script;
    g_nslots = n;
    g_ticks = 0;
    g_now = T0;
    g_nev = g_iev = 0;
    g_mono = 0;
    g_end = (int64_t)n * IVL_NS;
}

static int count(const char *hay, const char *needle)
{
    int n = 0;
    for (const char *p = hay; (p = strstr(p, needle)) != NULL; p++)
        n++;
    return n;
}

static void test_golden(const struct slot *script, int n, const struct soil_config *soil,
                        const char *const *must_have)
{
    static char ip_log[1 << 16], ip_state[4096];
    start_script(script, n);
    CHECK_EQ(run_loop("inproc", soil, false, ip_log, sizeof ip_log, ip_state, sizeof ip_state),
             MONITOR_TERMINATE);
    CHECK_EQ(g_ticks, n);

    start_script(script, n);
    for (int k = 0; k < n; k++)
        add_slot(k, &script[k], soil->backend == SOIL_BACKEND_GPIO, 1, true, true);
    CHECK_EQ(run_loop("multi", soil, true, g_log, sizeof g_log, g_state, sizeof g_state),
             MONITOR_TERMINATE);
    CHECK_EQ(g_iev, g_nev);  /* every datagram consumed */

    CHECK_STR(g_log, ip_log);
    CHECK_STR(g_state, ip_state);
    CHECK_EQ(count(g_log, "\n"), count(ip_log, "\n"));
    CHECK(strstr(g_state, "running=0\n") != NULL);
    for (; must_have && *must_have; must_have++)  /* the script really covers these */
        if (!strstr(g_log, *must_have)) {
            fprintf(stderr, "golden log lacks \"%s\"\n", *must_have);
            CHECK(0);
        }
}

static void test_golden_i2c(void)
{
    static const char *const want[] = {
        " level=61.2000 ", "soil=ERROR(no device at 0x36)",
        "ERROR capture failed: rpicam-still exited with status 1", "now=NIGHT",
        "EVENT watering detected", NULL,
    };
    test_golden(SCRIPT, NSLOTS, &SOIL_I2C, want);
}

static void test_golden_gpio(void)
{
    static const char *const want[] = {
        "soil=DRY raw=1 NEEDS WATER", "soil=ERROR(gpioget timeout)",
        "rpicam-still timed out", NULL,
    };
    test_golden(GPIO_SCRIPT, (int)(sizeof GPIO_SCRIPT / sizeof GPIO_SCRIPT[0]), &SOIL_GPIO,
                want);
}

/* A dead camera worker: ticks keep coming every interval + grace, soil intact. */
static void test_dead_camera(void)
{
    start_script(SCRIPT, 5);
    for (int k = 0; k < 5; k++)
        add_slot(k, &SCRIPT[0], false, 1, false, true);
    run_loop("deadcam", &SOIL_I2C, true, g_log, sizeof g_log, g_state, sizeof g_state);
    /* ticks at 70, 140, 210, 280 s (end of script 300 s) */
    CHECK_EQ(count(g_log, "ERROR capture failed: no reading from camera worker yet"), 4);
    CHECK_EQ(count(g_log, " soil=50.0000 raw=1100 temp=21.5 SOIL OK"), 4);
    CHECK_EQ(count(g_log, "2026-12-02T16:59:10 ERROR capture failed"), 1);
    CHECK_EQ(count(g_log, "EVENT sensor=camera state=LOST ticks=3"), 1);
    CHECK_EQ(count(g_log, "sensor=soil"), 0);
    /* 5 soil readings, 4 ticks: one was superseded, none counted twice. */
    CHECK_EQ(hub_cache()->slot[IPC_SENSOR_SOIL].superseded, 1);
}

/* A dead soil worker: the camera keeps ticking on arrival; soil fails with a reason. */
static void test_dead_soil(void)
{
    start_script(SCRIPT, 6);
    for (int k = 0; k < 6; k++)
        add_slot(k, &SCRIPT[0], false, 1, true, k < 2);
    run_loop("deadsoil", &SOIL_I2C, true, g_log, sizeof g_log, g_state, sizeof g_state);
    CHECK_EQ(count(g_log, " level=61.2000 "), 6);
    CHECK_EQ(count(g_log, "soil=ERROR(no new reading from soil worker (last seen "), 4);
    CHECK_EQ(count(g_log, "EVENT sensor=soil state=LOST ticks=3 reason=no new reading from"
                          " soil worker (last seen "), 1);
}

/* Restarts and malformed datagrams become hub EVENT lines. */
static void test_events(void)
{
    start_script(SCRIPT, 4);
    for (int k = 0; k < 4; k++) {
        if (k == 1 || k == 2)
            add_ev((int64_t)k * IVL_NS + 100 * MS, 2, NULL);
        if (k == 1)
            add_ev((int64_t)k * IVL_NS + 150 * MS, 2, NULL);
        add_slot(k, &SCRIPT[0], false, k < 2 ? 1 : 2, true, true);
    }
    run_loop("events", &SOIL_I2C, true, g_log, sizeof g_log, g_state, sizeof g_state);
    CHECK_EQ(count(g_log, "2026-12-02T17:00:00 EVENT worker=soil state=RESTARTED incarnation=2\n"),
             1);
    CHECK_EQ(count(g_log, "RESTARTED"), 1);
    /* At most one line a minute: the first bad datagram is reported at once,
     * the second (50 ms later) waits and is summed with the next minute's. */
    CHECK_EQ(count(g_log, "2026-12-02T16:59:00 EVENT ipc=MALFORMED count=1\n"), 1);
    CHECK_EQ(count(g_log, "2026-12-02T17:00:00 EVENT ipc=MALFORMED count=2\n"), 1);
    CHECK_EQ(count(g_log, "MALFORMED"), 2);
    CHECK_EQ(count(g_log, " soil=50.0000 raw=1100 temp=21.5 SOIL OK"), 4);  /* no reading lost */
}

int main(void)
{
    setenv("TZ", "UTC", 1);
    tzset();
    if (system("rm -rf " WORK " && mkdir -p " WORK) != 0 || chdir(WORK) != 0)
        return 1;
    if (sig_install() != 0 || sig_install_reload() != 0)
        return 1;
    test_cache();
    test_tick_rule();
    /* The loop echoes every line to stdout; keep the test output readable. */
    fflush(stdout);
    int saved_out = dup(STDOUT_FILENO);
    int devnull = open("/dev/null", O_WRONLY);
    if (saved_out < 0 || devnull < 0 || dup2(devnull, STDOUT_FILENO) < 0)
        return 1;
    close(devnull);
    test_golden_i2c();
    test_golden_gpio();
    test_dead_camera();
    test_dead_soil();
    test_events();
    fflush(stdout);
    if (dup2(saved_out, STDOUT_FILENO) < 0)
        return 1;
    close(saved_out);
    return test_report("test_hub");
}
