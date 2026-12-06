#define _GNU_SOURCE  /* ppoll, prctl names */

#include "hub.h"

#include <errno.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/prctl.h>
#include <time.h>
#include <unistd.h>

#include "camera.h"
#include "exit_codes.h"
#include "metrics.h"
#include "sig.h"
#include "soil.h"
#include "soil_i2c.h"
#include "state.h"
#include "worker.h"

/*
 * GPIO backend, no usable reading this tick. Deliberately outside enum
 * soil_status: soil_strerror() maps it to "read failed", because the
 * GPIO log text is fixed per status code. The detailed reason goes to
 * stderr (the journal). The I2C backend logs the detailed reason itself.
 */
#define HUB_SOIL_E_NO_READING 100

/* ---- reading cache ------------------------------------------------------ */

static const char *sensor_name(int sensor)
{
    return sensor == IPC_SENSOR_CAMERA ? "camera" : "soil";
}

void hub_cache_init(struct hub_cache *c)
{
    memset(c, 0, sizeof *c);
}

bool hub_cache_put(struct hub_cache *c, const struct ipc_msg *m, int64_t t_recv)
{
    if (m->sensor < 1 || m->sensor > IPC_SENSOR_COUNT)
        return false;
    struct hub_slot *s = &c->slot[m->sensor];
    bool restarted = s->seen && m->incarnation != s->msg.incarnation;
    if (s->fresh)
        s->superseded++;
    s->msg = *m;
    s->t_recv = t_recv;
    s->seen = true;
    s->fresh = true;
    s->received++;
    return restarted;
}

int hub_cache_take(struct hub_cache *c, enum ipc_sensor sensor, int64_t now,
                   int64_t max_age_ns, struct ipc_msg *out, char *why, size_t why_len)
{
    struct hub_slot *s = &c->slot[sensor];
    if (!s->seen) {
        snprintf(why, why_len, "no reading from %s worker yet", sensor_name(sensor));
        return -1;
    }
    if (!s->fresh || now - s->msg.t_done > max_age_ns) {
        snprintf(why, why_len, "no new reading from %s worker (last seen %llds ago)",
                 sensor_name(sensor), (long long)((now - s->t_recv) / NS_PER_S));
        s->fresh = false;  /* too old now means too old for every later tick */
        return -1;
    }
    s->fresh = false;
    *out = s->msg;
    return 0;
}

void hub_timing_set(struct hub_timing *t, int interval_s)
{
    t->interval_ns = (int64_t)interval_s * NS_PER_S;
    t->grace_ns = (int64_t)TICK_GRACE_S * NS_PER_S;
    t->max_age_ns = READING_MAX_AGE_S(interval_s) * NS_PER_S;
}

bool hub_tick_due(const struct hub_cache *c, const struct hub_timing *t, int64_t now,
                  int64_t *wake_at)
{
    const struct hub_slot *cam = &c->slot[IPC_SENSOR_CAMERA];
    const struct hub_slot *soil = &c->slot[IPC_SENSOR_SOIL];
    if (cam->fresh) {
        /* Pair it with the soil reading of the same slot, unless that worker
         * looks dead or the slot's grace is over: never wait unboundedly. */
        int64_t settle = cam->msg.t_sched + t->grace_ns;
        bool soil_ready = soil->fresh && soil->msg.t_sched >= cam->msg.t_sched;
        bool soil_alive = !soil->seen || now - soil->t_recv <= t->max_age_ns;
        if (soil_ready || !soil_alive || now >= settle)
            return true;
        *wake_at = settle;
        return false;
    }
    int64_t due = t->last_tick + t->interval_ns + t->grace_ns;
    if (now >= due)
        return true;
    *wake_at = due;
    return false;
}

/* ---- hub state around monitor_run ---------------------------------------- */

static struct {
    struct hub_cache cache;
    struct hub_timing timing;
    const struct hub_io *io;
    struct monitor_state *mon;
    bool ticking;              /* monitor_run reached its loop */
    bool reloaded;             /* already applied the pending SIGHUP to our timing */
    int64_t tick_now;          /* mono ns of the current tick */
    uint32_t restart_inc[IPC_SENSOR_COUNT + 1];  /* RESTARTED event to write, 0 none */
    uint64_t malformed_pending;
    bool malformed_reported;
    int64_t malformed_last;    /* mono ns of the last MALFORMED line */
    bool recv_warned;
    uint64_t tick_no;          /* --metrics tick rows */
    int64_t cam_used;          /* seq the current tick consumed, -1 none */
    uint32_t cam_inc;
    struct hub_whb_slot whb[IPC_SENSOR_COUNT + 1];  /* worker heartbeats, by sensor */
} g;

static hub_recv_any_fn g_recv_any;  /* outside g: hub_attach clears g */

void hub_whb_report(const struct hub_whb_slot *s, const char *name, int64_t now,
                    int64_t stale_ns, struct hb_worker *out)
{
    *out = (struct hb_worker){ .name = name };
    if (!s->seen || now - s->t_recv > stale_ns)
        return;
    out->known = true;
    out->pid = s->hb.pid;
    out->rss_kb = s->hb.rss_kb;
    out->age_s = (now - s->t_recv) / NS_PER_S;
}

/* monitor's heartbeat asks for camera(...) soil(...). */
static int hub_workers(struct hb_worker *out, int max, int64_t now, int interval_s)
{
    int n = 0;
    int64_t stale = WORKER_HB_STALE_S(interval_s) * NS_PER_S;
    for (int s = 1; s <= IPC_SENSOR_COUNT && n < max; s++)
        hub_whb_report(&g.whb[s], sensor_name(s), now, stale, &out[n++]);
    return n;
}

void hub_set_recv_any(hub_recv_any_fn fn)
{
    g_recv_any = fn;
}

const struct hub_whb_slot *hub_whb(enum ipc_sensor sensor)
{
    return &g.whb[sensor];
}

/* --metrics: the tick row, once the tick has consumed (or failed) both sensors. */
static void tick_row(const struct ipc_msg *soil)
{
    if (metrics_role() != METRICS_HUB)
        return;
    char row[METRICS_LINE_MAX];
    if (metrics_format_tick(row, sizeof row, ++g.tick_no, g.tick_now, g.cam_used,
                            soil ? (int64_t)soil->seq : -1, g.cam_inc,
                            soil ? soil->incarnation : 0) > 0)
        metrics_write(row);
}

/* Move everything queued into the cache. Never blocks. */
static void drain(void)
{
    for (;;) {
        struct ipc_msg m;
        struct ipc_whb hb;
        enum ipc_check bad = IPC_VALID;
        int r = g_recv_any ? g_recv_any(&m, &hb, &bad) : g.io->recv(&m, &bad);
        if (r == 0)
            return;
        if (r < 0) {
            if (!g.recv_warned)
                fprintf(stderr, "ps-hub: recv failed: %s\n", strerror(errno));
            g.recv_warned = true;
            return;
        }
        g.recv_warned = false;
        if (r == 2) {
            g.malformed_pending++;  /* counted and dropped, never trusted */
            continue;
        }
        if (r == 3) {  /* a worker heartbeat (validated): the newest per worker */
            g.whb[hb.sensor] = (struct hub_whb_slot){ true, hb, g.io->mono_ns() };
            continue;
        }
        int64_t t_recv = g.io->mono_ns();
        if (hub_cache_put(&g.cache, &m, t_recv))
            g.restart_inc[m.sensor] = m.incarnation;
        char row[METRICS_LINE_MAX];
        if (metrics_role() == METRICS_HUB
            && metrics_format_recv(row, sizeof row, sensor_name(m.sensor), m.incarnation, m.seq,
                                   m.t_done, t_recv) > 0)
            metrics_write(row);
    }
}

/* Hub-only EVENT lines. Only called once the session log is open. */
static void flush_events(void)
{
    char text[128];
    for (int s = 1; s <= IPC_SENSOR_COUNT; s++) {
        if (g.restart_inc[s] == 0)
            continue;
        snprintf(text, sizeof text, "EVENT worker=%s state=RESTARTED incarnation=%u",
                 sensor_name(s), (unsigned)g.restart_inc[s]);
        monitor_note_count(g.mon, text, HB_C_worker_restarts, 1);
        g.restart_inc[s] = 0;
    }
    int64_t now = g.io->mono_ns();
    if (g.malformed_pending > 0
        && (!g.malformed_reported
            || now - g.malformed_last >= (int64_t)HUB_MALFORMED_REPORT_S * NS_PER_S)) {
        snprintf(text, sizeof text, "EVENT ipc=MALFORMED count=%llu",
                 (unsigned long long)g.malformed_pending);
        /* ipc_malformed counts datagrams: the sum of these lines' count= */
        monitor_note_count(g.mon, text, HB_C_ipc_malformed, g.malformed_pending);
        g.malformed_pending = 0;
        g.malformed_reported = true;
        g.malformed_last = now;
    }
}

/* SIGHUP: the hub's own tick timing follows the new interval at once. The
 * loop itself reloads (and logs CONFIG reloaded) at the top of the next tick. */
static void reload_timing(void)
{
    struct config c;
    char why[160] = "";
    if (config_load_full(CONFIG_PATH, &c, NULL, NULL, NULL, why, sizeof why) == CONFIG_OK)
        hub_timing_set(&g.timing, c.interval_s);
}

/*
 * Wait until the tick rule says "tick" (true) or a stop signal arrives
 * (false). A SIGHUP retimes us and keeps waiting: the loop reloads, and
 * logs CONFIG reloaded, at the top of the tick that follows.
 */
static bool wait_tick(const volatile sig_atomic_t *abort_flag)
{
    if (!sig_reload_pending())
        g.reloaded = false;
    for (;;) {
        drain();
        flush_events();
        if ((abort_flag && *abort_flag) || sig_pending())
            return false;
        if (sig_reload_pending() && !g.reloaded) {
            reload_timing();
            g.reloaded = true;
        }
        monitor_heartbeat_poll(g.mon);  /* off: does nothing */
        int64_t now = g.io->mono_ns(), wake = 0;
        if (hub_tick_due(&g.cache, &g.timing, now, &wake))
            return true;
        int64_t hb = monitor_heartbeat_next();  /* INT64_MAX when off */
        g.io->wait(hb < wake ? hb : wake);
    }
}

/*
 * The loop's sleep hook. From monitor_run's sleep_s(0) just before the loop
 * on, it is where the hub waits for the next tick, so a SIGTERM there takes
 * the loop's clean stop path (no half-made tick line). Before that it is
 * the start-up clock wait's 1 s sleep: a real sleep that still drains the
 * socket.
 */
static void hub_sleep(int seconds)
{
    if (seconds == 0)  /* monitor_run, hub mode: just before the loop */
        g.ticking = true;
    if (g.ticking) {
        wait_tick(sig_flag());
        return;
    }
    int64_t deadline = g.io->mono_ns() + (int64_t)seconds * NS_PER_S;
    for (;;) {
        drain();
        if (sig_pending() || sig_reload_pending() || g.io->mono_ns() >= deadline)
            return;
        g.io->wait(deadline);
    }
}

/*
 * The camera driver hook: the sleep hook has already waited for the tick,
 * so this normally just serves the reading. The wait here is only a
 * safety net; a stop during it returns CAM_E_ABORTED, which the loop
 * handles as a stop mid-capture in the in-process model.
 */
static int hub_camera(fixed4_t *level, int timeout_ms, const volatile sig_atomic_t *abort_flag,
                      char *why, size_t why_len)
{
    (void)timeout_ms;
    g.ticking = true;
    if (!wait_tick(abort_flag)) {
        snprintf(why, why_len, "interrupted");
        return CAM_E_ABORTED;
    }
    int64_t now = g.io->mono_ns();
    g.timing.last_tick = now;
    g.tick_now = now;
    g.cam_used = -1;
    g.cam_inc = 0;
    struct ipc_msg m;
    if (hub_cache_take(&g.cache, IPC_SENSOR_CAMERA, now, g.timing.max_age_ns, &m,
                       why, why_len) != 0)
        return CAM_E_TIMEOUT;  /* any failure status: the text is what gets logged */
    g.cam_used = m.seq;
    g.cam_inc = m.incarnation;
    snprintf(why, why_len, "%s", m.reason);
    if (m.status != CAM_OK)
        return m.status;
    *level = m.light;
    return CAM_OK;
}

static int soil_take(struct ipc_msg *m, uint8_t kind, char *why, size_t why_len)
{
    if (hub_cache_take(&g.cache, IPC_SENSOR_SOIL, g.tick_now, g.timing.max_age_ns, m,
                       why, why_len) != 0) {
        tick_row(NULL);
        return -1;
    }
    tick_row(m);
    if (m->soil_kind != kind) {  /* only right after a reload changed soil_backend */
        snprintf(why, why_len, "soil worker used the %s backend, expected %s",
                 m->soil_kind == IPC_SOIL_GPIO ? "gpio" : "i2c",
                 kind == IPC_SOIL_GPIO ? "gpio" : "i2c");
        return -1;
    }
    return 0;
}

/* soil_i2c_measure, from the cache. Calibration is applied here, with the
 * same pure function the driver uses, so the worker only sends the raw count. */
static int hub_soil_i2c(bool *id_checked, int32_t dry_raw, int32_t wet_raw,
                        struct soil_i2c_reading *out, char *why, size_t why_len)
{
    (void)id_checked;
    struct ipc_msg m;
    if (soil_take(&m, IPC_SOIL_I2C, why, why_len) != 0)
        return SOIL_I2C_E_IO;
    if (m.status != SOIL_I2C_OK) {
        snprintf(why, why_len, "%s", m.reason);
        return m.status;
    }
    if (wet_raw <= dry_raw) {
        snprintf(why, why_len, "%s", soil_i2c_strerror(SOIL_I2C_E_CAL));
        return SOIL_I2C_E_CAL;
    }
    struct soil_i2c_reading r = { .raw = m.soil_raw };
    soil_i2c_moisture(r.raw, dry_raw, wet_raw, &r.moisture);
    if (m.temp_valid) {
        r.temp_x10 = m.temp_x10;
        r.temp_ok = true;
    }
    *out = r;
    return SOIL_I2C_OK;
}

/* soil_read(&soil_gpioget_ops, ...), from the cache. */
static int hub_soil_gpio(soil_state_t *out)
{
    struct ipc_msg m;
    char why[160];
    if (soil_take(&m, IPC_SOIL_GPIO, why, sizeof why) != 0) {
        fprintf(stderr, "ps-hub: soil: %s\n", why);
        return HUB_SOIL_E_NO_READING;
    }
    if (m.status != SOIL_OK)
        return m.status;
    *out = m.soil_raw == SOIL_RAW_DRY ? SOIL_DRY : SOIL_WET;
    return SOIL_OK;
}

void hub_attach(struct monitor_state *mon, const struct hub_io *io, clock_now_fn now,
                int interval_s)
{
    memset(&g, 0, sizeof g);
    g.io = io;
    g.mon = mon;
    hub_cache_init(&g.cache);
    hub_timing_set(&g.timing, interval_s);
    g.timing.last_tick = io->mono_ns();  /* first tick at the latest interval + grace from now */
    const struct monitor_hooks h = {
        .camera = hub_camera, .soil_i2c = hub_soil_i2c, .now = now,
        .sleep_s = hub_sleep, .tmp_dir = CAM_TMP_DIR,
    };
    monitor_set_hooks(&h);
    monitor_set_soil_gpio(hub_soil_gpio);
    monitor_set_hub_mode(true);
    monitor_set_mono(io->mono_ns);
    monitor_set_heartbeat_workers(hub_workers);
}

void hub_detach(void)
{
    monitor_set_hooks(NULL);
    monitor_set_soil_gpio(NULL);
    monitor_set_hub_mode(false);
    monitor_set_mono(NULL);
    monitor_set_heartbeat_workers(NULL);
    g_recv_any = NULL;
}

const struct hub_cache *hub_cache(void)
{
    return &g.cache;
}

/* ---- the --hub process ---------------------------------------------------- */

static int g_fd = -1;
static sigset_t g_origmask;  /* signals are unblocked only inside ppoll */

static int real_wait(int64_t deadline)
{
    int64_t left = deadline - mono_ns();
    if (left <= 0)
        return 0;
    struct timespec ts = { (time_t)(left / NS_PER_S), (long)(left % NS_PER_S) };
    struct pollfd pfd = { .fd = g_fd, .events = POLLIN };
    int r = ppoll(&pfd, 1, &ts, &g_origmask);
    if (r > 0)
        return 1;
    if (r == 0)
        return 0;
    if (errno == EINTR)
        return -1;
    /* Should never happen; nap so a persistent error cannot spin the CPU. */
    struct timespec nap = { 0, 200 * 1000 * 1000 };
    nanosleep(&nap, NULL);
    return 0;
}

static int real_recv(struct ipc_msg *out, enum ipc_check *why_bad)
{
    return ipc_recv(g_fd, out, why_bad);
}

static const struct hub_io REAL_IO = { mono_ns, real_wait, real_recv };

static int real_recv_any(struct ipc_msg *out, struct ipc_whb *hb, enum ipc_check *why_bad)
{
    return ipc_recv_any(g_fd, out, hb, why_bad);
}

static time_t wall_now(void) { return time(NULL); }

int hub_run(const struct config *cfg, const struct soil_config *soil,
            const struct daylight_config *day, struct monitor_state *mon,
            uint32_t incarnation)
{
    prctl(PR_SET_NAME, "ps-hub", 0, 0, 0);
    /* Our supervisor took this lock before spawning us; without it, an old
     * hub might still own state/hub.sock and we must not unlink it. */
    if (state_lock_held(LOCK_PATH) != 1) {
        fprintf(stderr, "ps-hub: no supervisor holds %s; run plantsense --monitor\n",
                LOCK_PATH);
        return PS_EXIT_USAGE;
    }
    char path[PATH_MAX] = "<working directory>/" IPC_SOCK_PATH;
    struct sockaddr_un addr;
    socklen_t alen;
    if (ipc_default_path(path, sizeof path) != 0 || ipc_addr(path, &addr, &alen) != 0) {
        fprintf(stderr, "ps-hub: socket path %s is too long for AF_UNIX (max %zu bytes)\n",
                path, sizeof addr.sun_path - 1);
        return PS_EXIT_SOCKPATH;
    }
    sigset_t block;
    sigemptyset(&block);
    sigaddset(&block, SIGINT);
    sigaddset(&block, SIGTERM);
    sigaddset(&block, SIGHUP);
    if (sigprocmask(SIG_BLOCK, &block, &g_origmask) != 0) {
        perror("ps-hub: sigprocmask");
        return PS_EXIT_IO;
    }
    if (ipc_bind(path, &g_fd) != 0) {
        fprintf(stderr, "ps-hub: cannot bind %s: %s\n", path, strerror(errno));
        sigprocmask(SIG_SETMASK, &g_origmask, NULL);
        return PS_EXIT_IO;
    }
    printf("ps-hub: incarnation %u listening on %s\n", (unsigned)incarnation, path);

    hub_attach(mon, &REAL_IO, wall_now, cfg->interval_s);
    if (monitor_heartbeat_interval() > 0)
        hub_set_recv_any(real_recv_any);
    enum monitor_result r = monitor_run(mon, cfg, soil, day);
    hub_detach();
    close(g_fd);
    g_fd = -1;
    unlink(path);  /* still under the supervisor's lock */
    sigprocmask(SIG_SETMASK, &g_origmask, NULL);

    switch (r) {
    case MONITOR_STOPPED:
    case MONITOR_TERMINATE: return PS_EXIT_OK;
    case MONITOR_E_LOCKED:  return PS_EXIT_LOCKED;
    case MONITOR_E_CAMERA:  return PS_EXIT_CAMERA;
    case MONITOR_E_IO:      return PS_EXIT_IO;
    }
    return PS_EXIT_IO;
}
