#define _GNU_SOURCE  /* prctl names */

#include "worker.h"

#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <string.h>
#include <sys/prctl.h>
#include <time.h>
#include <unistd.h>

#include "camera.h"
#include "exit_codes.h"
#include "heartbeat.h"
#include "hwlock.h"
#include "metrics.h"
#include "sig.h"
#include "soil.h"
#include "soil_i2c.h"

/*
 * Longest single clock_nanosleep. The sleep targets the absolute slot, but
 * a SIGTERM landing between "check the flag" and "go to sleep" would
 * otherwise wait out the whole interval (an hour at most). Waking once a
 * second bounds that to 1 s at no cost in schedule accuracy.
 */
#define WORKER_NAP_MAX_NS NS_PER_S

int64_t next_deadline(int64_t now_ns, int64_t anchor_ns, int64_t period_ns)
{
    if (period_ns <= 0)
        return now_ns;
    int64_t since = now_ns - anchor_ns;
    int64_t k = since / period_ns;          /* floor division, also for since < 0 */
    if (since % period_ns != 0 && since < 0)
        k--;
    return anchor_ns + (k + 1) * period_ns;
}

int64_t mono_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * NS_PER_S + ts.tv_nsec;
}

/* 0 at the deadline, -1 when a signal (stop or reload) wants attention. */
static int sleep_until(int64_t deadline)
{
    for (;;) {
        if (sig_pending() || sig_reload_pending())
            return -1;
        int64_t now = mono_ns();
        if (now >= deadline)
            return 0;
        int64_t until = deadline - now > WORKER_NAP_MAX_NS ? now + WORKER_NAP_MAX_NS : deadline;
        struct timespec ts = { (time_t)(until / NS_PER_S), (long)(until % NS_PER_S) };
        clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, NULL);  /* EINTR: re-check */
    }
}

static int g_hb_s;  /* 0: no worker heartbeats */

void worker_set_heartbeat(int hb_s)
{
    g_hb_s = hb_s > 0 ? hb_s : 0;
}

/* One heartbeat datagram. Dropped (hub restarting) is fine: the next one comes. */
static void send_heartbeat(int sock, const struct sockaddr_un *addr, socklen_t alen,
                           enum ipc_sensor sensor, uint32_t incarnation)
{
    int64_t rss, hwm;
    hb_read_self(&rss, &hwm);  /* -1 on failure: the hub prints rss_kb=NA */
    struct ipc_whb h;
    ipc_whb_init(&h, sensor, incarnation, (int32_t)getpid(), rss, mono_ns());
    ipc_send_whb(sock, addr, alen, &h);
}

static const char *sensor_name(enum ipc_sensor s)
{
    return s == IPC_SENSOR_CAMERA ? "camera" : "soil";
}

/* One read with the existing drivers, into m. 1 read, 0 aborted by our stop signal. */
static int read_sensor(enum ipc_sensor sensor, const struct soil_config *soil,
                       bool *id_checked, struct ipc_msg *m)
{
    char why[160] = "ok";
    if (sensor == IPC_SENSOR_CAMERA) {
        fixed4_t level = 0;
        /* camera_measure deletes its temp image on every path, abort included. */
        int rc = camera_measure(&level, CAM_TIMEOUT_MS, sig_flag(), why, sizeof why);
        if (rc == CAM_E_ABORTED)
            return 0;
        m->status = rc;
        m->light = rc == CAM_OK ? level : 0;
    } else if (soil->backend == SOIL_BACKEND_GPIO) {
        soil_state_t st = SOIL_WET;
        int rc = soil_read(&soil_gpioget_ops, &st);
        if (rc == SOIL_E_ABORTED)
            return 0;
        m->soil_kind = IPC_SOIL_GPIO;
        m->status = rc;
        m->soil_raw = rc == SOIL_OK ? soil_state_raw(st) : 0;
        snprintf(why, sizeof why, "%s", soil_strerror(rc));
    } else {
        struct soil_i2c_reading r;
        int rc = soil_i2c_measure(id_checked, soil->dry_raw, soil->wet_raw, &r, why, sizeof why);
        if (rc == SOIL_I2C_E_ABORTED)
            return 0;
        m->soil_kind = IPC_SOIL_I2C;
        m->status = rc;
        if (rc == SOIL_I2C_OK) {
            /* The RAW count: the hub applies its own calibration. */
            m->soil_raw = r.raw;
            m->temp_valid = r.temp_ok
                         && r.temp_x10 >= IPC_TEMP_MIN_X10 && r.temp_x10 <= IPC_TEMP_MAX_X10;
            m->temp_x10 = m->temp_valid ? r.temp_x10 : 0;
        }
    }
    ipc_set_reason(m, why);
    return 1;
}

/* SIGHUP: reread the file; keep the old settings if it is invalid. */
static void reload(const char *name, struct config *cfg, struct soil_config *soil,
                   bool *id_checked)
{
    struct config c;
    struct soil_config s;
    char why[160] = "";
    if (config_load_full(CONFIG_PATH, &c, &s, NULL, NULL, why, sizeof why) != CONFIG_OK) {
        fprintf(stderr, "ps-%s: config reload failed: %s; keeping previous settings\n",
                name, why);
        return;
    }
    if (s.backend != soil->backend)
        *id_checked = false;
    *cfg = c;
    *soil = s;
}

int worker_run(enum ipc_sensor sensor, uint32_t incarnation, const struct config *cfg_in,
               const struct soil_config *soil_in)
{
    const char *name = sensor_name(sensor);
    prctl(PR_SET_NAME, sensor == IPC_SENSOR_CAMERA ? "ps-camera" : "ps-soil", 0, 0, 0);
    struct config cfg = *cfg_in;
    struct soil_config soil = *soil_in;

    char path[PATH_MAX] = "<working directory>/" IPC_SOCK_PATH;
    struct sockaddr_un addr;
    socklen_t alen;
    if (ipc_default_path(path, sizeof path) != 0 || ipc_addr(path, &addr, &alen) != 0) {
        fprintf(stderr, "ps-%s: socket path %s is too long for AF_UNIX (max %zu bytes)\n",
                name, path, sizeof addr.sun_path - 1);
        return PS_EXIT_SOCKPATH;
    }
    int sock = -1, hw = -1;
    if (ipc_sender_open(&sock) != 0) {
        fprintf(stderr, "ps-%s: socket: %s\n", name, strerror(errno));
        return PS_EXIT_IO;
    }
    if (hwlock_open(HW_LOCK_PATH, &hw) != 0) {
        fprintf(stderr, "ps-%s: cannot open %s: %s\n", name, HW_LOCK_PATH, strerror(errno));
        close(sock);
        return PS_EXIT_IO;
    }
    enum hw_device dev = sensor == IPC_SENSOR_CAMERA ? HW_CAMERA : HW_SOIL;

    if (sensor == IPC_SENSOR_CAMERA) {
        /* Under the camera lock, so an image the menu panel is capturing
         * right now is never mistaken for a leftover. */
        if (hwlock_acquire(hw, HW_CAMERA, sig_flag()) == 0) {
            int n = camera_cleanup_stale(CAM_TMP_DIR);
            hwlock_release(hw, HW_CAMERA);
            if (n > 0)
                fprintf(stderr, "ps-camera: removed %d stale temp image(s) from %s\n",
                        n, CAM_TMP_DIR);
        }
    }
    printf("ps-%s: incarnation %u, every %d s\n", name, (unsigned)incarnation, cfg.interval_s);

    bool id_checked = false;
    uint32_t seq = 0;
    bool send_warned = false;
    int64_t period = (int64_t)cfg.interval_s * NS_PER_S;
    int64_t next = next_deadline(mono_ns(), 0, period);
    int64_t hb_period = (int64_t)WORKER_HB_S(g_hb_s) * NS_PER_S;
    int64_t hb_next = INT64_MAX;
    if (g_hb_s > 0) {
        send_heartbeat(sock, &addr, alen, sensor, incarnation);
        hb_next = mono_ns() + hb_period;
    }
    while (!sig_pending()) {
        if (sleep_until(hb_next < next ? hb_next : next) != 0) {
            if (sig_take_reload()) {
                reload(name, &cfg, &soil, &id_checked);
                int64_t p = (int64_t)cfg.interval_s * NS_PER_S;
                if (p != period) {
                    period = p;
                    next = next_deadline(mono_ns(), 0, period);
                }
            }
            continue;  /* the loop condition handles a stop */
        }
        int64_t now = mono_ns();
        if (now >= hb_next) {
            send_heartbeat(sock, &addr, alen, sensor, incarnation);
            hb_next = next_heartbeat_deadline(hb_next, now, hb_period);
        }
        if (now < next)
            continue;  /* woke for the heartbeat only */
        struct ipc_msg m;
        ipc_msg_init(&m, sensor, incarnation, ++seq);
        m.t_sched = next;
        m.t_start = mono_ns();
        if (hwlock_acquire(hw, dev, sig_flag()) != 0) {
            if (sig_pending())
                break;
            fprintf(stderr, "ps-%s: %s: %s; reading without it\n", name, HW_LOCK_PATH,
                    strerror(errno));
            if (read_sensor(sensor, &soil, &id_checked, &m) == 0)
                break;
        } else {
            int got = read_sensor(sensor, &soil, &id_checked, &m);
            hwlock_release(hw, dev);
            if (got == 0)
                break;
        }
        m.t_done = mono_ns();
        if (m.t_done < m.t_start)
            m.t_done = m.t_start;
        enum ipc_send_result sr = ipc_send(sock, &addr, alen, &m);
        if (sr == IPC_SEND_ERROR && !send_warned)
            fprintf(stderr, "ps-%s: send to hub failed: %s (will keep trying)\n", name,
                    strerror(errno));
        send_warned = sr == IPC_SEND_ERROR;
        char row[METRICS_LINE_MAX];
        if (metrics_role() == METRICS_WORKER
            && metrics_format_read(row, sizeof row, "multi", name, incarnation, m.seq, m.t_sched,
                                   m.t_start, m.t_done, m.status == 0, m.status) > 0)
            metrics_write(row);
        /* After the read, not after the old deadline: overruns skip slots. */
        next = next_deadline(mono_ns(), 0, period);
    }
    hwlock_close(&hw);
    close(sock);
    return PS_EXIT_OK;
}
