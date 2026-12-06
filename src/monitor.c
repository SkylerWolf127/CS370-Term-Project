#define _POSIX_C_SOURCE 200809L

#include "monitor.h"

#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "camera.h"
#include "dry_model.h"
#include "explain.h"
#include "metrics.h"
#include "sig.h"
#include "soil.h"
#include "soil_i2c.h"
#include "state.h"
#include "worker.h"

#define NAP_MS 200  /* bounds how long a signal can go unnoticed while idle */

/*
 * Today's light total. File-scope (not in struct monitor_state, which stays
 * unchanged) so it survives Ctrl-C -> menu -> monitor again. Saved in
 * state/state.txt and restored at start when the date matches and the
 * clock is sane.
 */
static struct daylight_state g_day;

/*
 * Sensor health. Deliberately no exit-on-failure and no reboot
 * escalation: restarting would not reconnect a cable. A LOST sensor is
 * logged once, retried once per tick, and the other sensor keeps going.
 */
static struct sensor_health g_cam, g_soil;

/* Fusion: off until main.c says otherwise (see monitor.h). */
static struct fusion_config g_fusion_cfg = { false };
static struct fusion_state g_fusion;
/* The drying model: learned over days, so it lives in state/state.txt.
 * Opt-in (monitor_attach_dry_model): detached, the loop is exactly the
 * Phase A loop, with no dry_ keys, eta= fields or watering EVENTs. */
static struct dry_state g_dry;
static bool g_dry_attached;
/* "Faster than this light explains": opt-in on top of the drying model. */
static struct explain_state g_explain;
static bool g_explain_attached;

/* Hub mode (mechanism E): the supervisor holds the instance lock and the
 * camera worker owns temp-image cleanup. Off: exactly the old loop. */
static bool g_hub_mode;

static int default_soil_gpio(soil_state_t *out) { return soil_read(&soil_gpioget_ops, out); }
static monitor_soil_gpio_fn g_soil_gpio = default_soil_gpio;

static bool g_started;      /* lock taken and recovery done this process */
static int g_lock_fd = -1;
static int64_t g_prev_tick; /* 0: no tick yet this monitor_run */
static bool g_state_warned; /* state write failure already reported */
static time_t g_session_start; /* when this process's session log was opened */

/* Running counts: always kept, persisted and logged only with the heartbeat on. */
static struct hb_counters g_cnt;
static struct {
    int interval_s;               /* 0: off */
    int64_t (*mono)(void);
    monitor_hb_workers_fn workers;
    uint64_t starts;              /* process starts, from state/state.txt, this one included */
    uint64_t seq;
    int64_t t0;                   /* mono at start-up: uptime */
    int64_t next;                 /* mono deadline of the next periodic heartbeat */
    bool started;                 /* reason=start written */
} g_hb = { .mono = mono_ns };

/* Sleep up to `seconds`, waking early for a signal. */
static void wait_interval(int seconds)
{
    struct timespec start, now;
    clock_gettime(CLOCK_MONOTONIC, &start);
    for (;;) {
        if (sig_pending() || sig_reload_pending())  /* a reload applies right away */
            return;
        clock_gettime(CLOCK_MONOTONIC, &now);
        long long ms = (now.tv_sec - start.tv_sec) * 1000LL
                     + (now.tv_nsec - start.tv_nsec) / 1000000;
        if (ms >= seconds * 1000LL)
            return;
        struct timespec nap = { 0, NAP_MS * 1000L * 1000L };
        nanosleep(&nap, NULL);
    }
}

static time_t real_now(void) { return time(NULL); }

#define REAL_HOOKS { camera_measure, soil_i2c_measure, real_now, wait_interval, CAM_TMP_DIR }
static struct monitor_hooks g_hooks = REAL_HOOKS;

void monitor_set_hooks(const struct monitor_hooks *h)
{
    static const struct monitor_hooks real = REAL_HOOKS;
    g_hooks = h ? *h : real;
}

void monitor_set_fusion(const struct fusion_config *f)
{
    g_fusion_cfg = *f;
}

void monitor_set_hub_mode(bool on)
{
    g_hub_mode = on;
}

void monitor_set_soil_gpio(monitor_soil_gpio_fn fn)
{
    g_soil_gpio = fn ? fn : default_soil_gpio;
}

void monitor_attach_dry_model(bool attach)
{
    g_dry_attached = attach;
}

void monitor_attach_explain(bool attach)
{
    g_explain_attached = attach;
}

void monitor_health(struct sensor_health *camera, struct sensor_health *soil)
{
    if (camera)
        *camera = g_cam;
    if (soil)
        *soil = g_soil;
}

/* The only place day/night mode reads the clock. */
static struct daylight_clock local_clock(time_t now)
{
    struct daylight_clock c = { 0, 0 };
    struct tm tm;
    if (localtime_r(&now, &tm)) {
        c.date = (int32_t)((tm.tm_year + 1900) * 10000 + (tm.tm_mon + 1) * 100 + tm.tm_mday);
        c.minutes = tm.tm_hour * 60 + tm.tm_min;
    }
    return c;
}

void monitor_init(struct monitor_state *m)
{
    m->log.fp = NULL;
    m->log_open = false;
    light_stats_init(&m->stats);
    m->soil_id_checked = false;
    daylight_state_init(&g_day);
    dry_state_init(&g_dry);
    explain_state_init(&g_explain);
    health_init(&g_cam);
    health_init(&g_soil);
    g_started = false;
    g_prev_tick = 0;
    g_state_warned = false;
    memset(&g_cnt, 0, sizeof g_cnt);
    g_hb.starts = 0;
    g_hb.seq = 0;
    g_hb.started = false;
}

void monitor_set_heartbeat(int interval_s)
{
    g_hb.interval_s = interval_s > 0 ? interval_s : 0;
}

int monitor_heartbeat_interval(void)
{
    return g_hb.interval_s;
}

void monitor_set_mono(int64_t (*fn)(void))
{
    g_hb.mono = fn ? fn : mono_ns;
}

void monitor_set_heartbeat_workers(monitor_hb_workers_fn fn)
{
    g_hb.workers = fn;
}

const struct hb_counters *monitor_counters(void)
{
    return &g_cnt;
}

bool monitor_holds_lock(void)
{
    return g_lock_fd >= 0;
}

int monitor_close(struct monitor_state *m)
{
    state_unlock(&g_lock_fd);
    g_started = false;
    if (!m->log_open)
        return 0;
    m->log_open = false;
    return log_close(&m->log);
}

/* "<timestamp> EVENT ...": the token after the timestamp. */
static bool is_event(const char *line)
{
    const char *sp = strchr(line, ' ');
    return sp && strncmp(sp + 1, "EVENT ", 6) == 0;
}

static int emit(struct monitor_state *m, const char *line)
{
    puts(line);
    int rc = log_write_line(&m->log, line);
    if (rc < 0) {
        g_cnt.log_write_err++;
        fprintf(stderr, "ERROR: writing %s: %s\n", m->log.path, strerror(errno));
        return -1;
    }
    if (is_event(line))
        g_cnt.events++;
    if (rc > 0) {
        /* Not fatal: the line reached the kernel, it just may not survive a
         * power cut. Say so on the terminal and in the log itself. */
        int e = errno;
        fprintf(stderr, "ERROR: fsync %s failed: %s\n", m->log.path, strerror(e));
        char text[160], note[LOG_LINE_MAX];
        snprintf(text, sizeof text, "ERROR fsync failed: %s", strerror(e));
        log_format_note(note, sizeof note, g_hooks.now(), text);
        if (log_write_line(&m->log, note) < 0) {
            g_cnt.log_write_err++;
            return -1;
        }
        g_cnt.fsync_err++;  /* one per "ERROR fsync failed" line */
    }
    return 0;
}

/* emit, then *counter += 1 if the line was written. */
static int emit_count(struct monitor_state *m, const char *line, uint64_t *counter)
{
    if (emit(m, line) != 0)
        return -1;
    (*counter)++;
    return 0;
}

/* One HEARTBEAT line. A write or fsync failure is reported and counted by
 * emit and never stops the program. */
static void heartbeat_emit(struct monitor_state *m, const char *reason)
{
    int64_t now = g_hb.mono();
    int64_t rss, hwm;
    if (hb_read_self(&rss, &hwm) != 0)
        g_cnt.rss_read_err++;
    struct hb_worker w[4];
    int nw = g_hb.workers ? g_hb.workers(w, 4, now, g_hb.interval_s) : 0;
    struct hb_session h = {
        .when = g_hooks.now(), .seq = g_hb.seq++, .reason = reason, .pid = (int32_t)getpid(),
        .uptime_s = (now - g_hb.t0) / NS_PER_S, .starts = g_hb.starts,
        .rss_kb = rss, .hwm_kb = hwm, .workers = nw > 0 ? w : NULL, .n_workers = nw, .c = &g_cnt,
    };
    char line[HB_LINE_MAX];
    if (hb_format_session(line, sizeof line, &h) < 0) {
        fprintf(stderr, "ERROR: heartbeat line too long\n");
        return;
    }
    emit(m, line);
}

int64_t monitor_heartbeat_next(void)
{
    return g_hb.interval_s > 0 && g_hb.started ? g_hb.next : INT64_MAX;
}

void monitor_heartbeat_poll(struct monitor_state *m)
{
    if (g_hb.interval_s <= 0 || !g_hb.started || !m->log_open)
        return;
    int64_t now = g_hb.mono();
    if (now < g_hb.next)
        return;
    heartbeat_emit(m, "periodic");
    g_hb.next = next_heartbeat_deadline(g_hb.next, now, (int64_t)g_hb.interval_s * NS_PER_S);
}

/* In-process, heartbeat on: sleep `seconds` in pieces that end at each
 * heartbeat deadline, so the heartbeat never waits for the next tick. */
static void heartbeat_sleep(struct monitor_state *m, int seconds)
{
    int64_t end = g_hb.mono() + (int64_t)seconds * NS_PER_S;
    for (;;) {
        monitor_heartbeat_poll(m);
        if (sig_pending() || sig_reload_pending())
            return;
        int64_t now = g_hb.mono();
        if (now >= end)
            return;
        int64_t wake = end < g_hb.next ? end : g_hb.next;
        g_hooks.sleep_s((int)((wake - now + NS_PER_S - 1) / NS_PER_S));
    }
}

static void save_state(const struct monitor_state *m, bool running, time_t tick)
{
    struct run_state st = {
        .running = running,
        .last_tick = (int64_t)tick,
        .light_date = g_day.date,
        .light_today_s = g_day.today_s,
        .light_summary_done = g_day.summary_done,
        .started = (int64_t)g_session_start,
        .camera_lost = g_cam.state == SENSOR_LOST,
        .soil_lost = g_soil.state == SENSOR_LOST,
    };
    const char *base = strrchr(m->log.path, '/');
    base = base ? base + 1 : m->log.path;
    size_t n = strlen(base);  /* "session_YYYYMMDD_HHMMSS.txt": always fits */
    if (n < sizeof st.session)
        memcpy(st.session, base, n + 1);
    const struct dry_state *dry = g_dry_attached ? &g_dry : NULL;
    if ((g_hb.interval_s > 0 ? state_save_counters(STATE_PATH, &st, dry, &g_cnt, g_hb.starts)
                             : state_save_full(STATE_PATH, &st, dry)) != 0) {
        if (!g_state_warned)
            fprintf(stderr, "WARNING: cannot write %s: %s (will keep trying)\n",
                    STATE_PATH, strerror(errno));
        g_state_warned = true;
    } else {
        g_state_warned = false;
    }
}

static enum monitor_result stop_result(void)
{
    int signo = sig_pending();
    sig_clear();
    return signo == SIGTERM ? MONITOR_TERMINATE : MONITOR_STOPPED;
}

/*
 * Once per process: lock, clean up, read the previous run's state, check
 * the clock, open the session log and write the RECOVERY line if needed.
 * Returns 0 to carry on, else -1 with *res set.
 */
static int startup(struct monitor_state *m, const struct daylight_config *day,
                   enum monitor_result *res)
{
    g_hb.t0 = g_hb.mono();
    if (mkdir(STATE_DIR, 0755) != 0 && errno != EEXIST) {
        fprintf(stderr, "ERROR: cannot create %s/: %s\n", STATE_DIR, strerror(errno));
        *res = MONITOR_E_IO;
        return -1;
    }
    int lr = g_hub_mode ? 0 : state_lock(LOCK_PATH, &g_lock_fd);
    if (lr == 1) {
        fprintf(stderr, "plantsense is already running\n");
        *res = MONITOR_E_LOCKED;
        return -1;
    }
    if (lr != 0) {
        fprintf(stderr, "ERROR: cannot lock %s: %s\n", LOCK_PATH, strerror(errno));
        *res = MONITOR_E_IO;
        return -1;
    }
    /* Safe only now: with the lock held, no other instance owns those files. */
    int stale = g_hub_mode ? 0 : camera_cleanup_stale(g_hooks.tmp_dir);

    struct run_state prev;
    char why[160] = "";
    enum state_load_result ls = state_load(STATE_PATH, &prev, why, sizeof why);
    if (ls == STATE_CORRUPT)
        fprintf(stderr, "WARNING: %s; previous run state unknown.\n", why);
    if (g_hb.interval_s > 0) {  /* totals run across restarts; bad keys mean zeros */
        state_load_counters(STATE_PATH, &g_cnt, &g_hb.starts);
        g_hb.starts++;
    }

    bool clock_ok = true;
    int64_t behind = 0;
    if (ls == STATE_LOADED && (int64_t)g_hooks.now() < prev.last_tick) {
        printf("Clock is behind the last recorded tick; waiting up to %d s for it...\n",
               CLOCK_WAIT_MAX_S);
        switch (clock_wait_sane(prev.last_tick, CLOCK_WAIT_MAX_S, g_hooks.now,
                                g_hooks.sleep_s, sig_flag(), &behind)) {
        case CLOCK_STOPPED:
            *res = stop_result();
            return -1;
        case CLOCK_BEHIND:
            clock_ok = false;
            break;
        case CLOCK_OK:
            break;
        }
    }

    time_t now = g_hooks.now();
    /* Bad or missing dry_ keys: learn from zero. A long gap since prev_t
     * is skipped by the model itself (MAX_GAP_FACTOR). */
    state_load_dry(STATE_PATH, &g_dry);
    bool light_restored = false;
    char light[64] = "";
    if (ls == STATE_LOADED) {
        if (!day->enabled) {
            snprintf(light, sizeof light, "reset(day/night mode off)");
        } else if (!clock_ok) {
            snprintf(light, sizeof light, "reset(clock behind)");
        } else if (prev.light_date == 0 || prev.light_date != local_clock(now).date) {
            snprintf(light, sizeof light, "reset(date changed)");
        } else {
            /* light_date is only ever set by a daytime tick on that date. */
            g_day.date = prev.light_date;
            g_day.today_s = prev.light_today_s;
            g_day.had_day_tick = true;
            g_day.summary_done = prev.light_summary_done;
            light_restored = true;
            char h[16];
            snprintf(light, sizeof light, "restored(%sh)",
                     daylight_format_tenths(daylight_seconds_to_tenths(g_day.today_s),
                                            h, sizeof h));
        }
    }

    if (!light_restored) {  /* p = light_today / seen: both or neither */
        g_dry.seen_today_s = 0;
        g_dry.seen_date = 0;
    }

    if (log_open(&m->log, LOG_DIR, now) != 0) {
        fprintf(stderr, "ERROR: cannot open session log in %s/: %s\n",
                LOG_DIR, strerror(errno));
        *res = MONITOR_E_IO;
        return -1;
    }
    m->log_open = true;
    g_session_start = now;

    char line[LOG_LINE_MAX];
    if (ls == STATE_LOADED && prev.running) {
        char old[LOG_PATH_MAX + STATE_SESSION_MAX];
        snprintf(old, sizeof old, "%s/%s", LOG_DIR, prev.session);
        log_format_recovery(line, sizeof line, now, prev.last_tick, prev.session,
                            (int64_t)now - prev.last_tick, light,
                            state_ends_with_newline(old) == 0);
        if (emit_count(m, line, &g_cnt.recovery) != 0)
            goto io;
    }
    if (ls == STATE_CORRUPT) {
        char text[200];
        snprintf(text, sizeof text, "WARNING state unknown: %s", why);
        log_format_note(line, sizeof line, now, text);
        if (emit(m, line) != 0)
            goto io;
    }
    if (!clock_ok) {
        log_format_event_clock(line, sizeof line, now, "BEHIND", behind);
        if (emit_count(m, line, &g_cnt.clock_events) != 0)
            goto io;
    }
    if (stale > 0) {
        char text[128];
        snprintf(text, sizeof text, "CLEANUP removed %d stale temp image(s) from %s",
                 stale, g_hooks.tmp_dir);
        log_format_note(line, sizeof line, now, text);
        if (emit(m, line) != 0)
            goto io;
    }
    g_started = true;
    return 0;
io:
    *res = MONITOR_E_IO;
    return -1;
}

int monitor_note(struct monitor_state *m, const char *text)
{
    if (!m->log_open)
        return -1;
    char line[LOG_LINE_MAX];
    log_format_note(line, sizeof line, g_hooks.now(), text);
    return emit(m, line);
}

int monitor_note_count(struct monitor_state *m, const char *text, enum hb_counter_id id,
                       uint64_t n)
{
    if (monitor_note(m, text) != 0)
        return -1;
    *hb_counter(&g_cnt, id) += n;
    return 0;
}

/* Feed one tick into a sensor's health; emit its event line, if any. */
static int track(struct monitor_state *m, struct sensor_health *h, const char *name,
                 bool ok, time_t now, const char *reason)
{
    int64_t down = 0;
    char line[LOG_LINE_MAX];
    uint64_t *counter = NULL;
    switch (health_update(h, ok, now, reason, &down)) {
    case HEALTH_NONE:
        return 0;
    case HEALTH_LOST:
        log_format_event_lost(line, sizeof line, now, name, h->fails, h->reason);
        counter = &g_cnt.lost;
        break;
    case HEALTH_RECOVERED:
        log_format_event_recovered(line, sizeof line, now, name, down);
        counter = &g_cnt.recovered;
        break;
    }
    return emit_count(m, line, counter);
}

/*
 * SIGHUP (systemctl --user reload plantsense): reread plantsense.conf. A bad
 * file is logged and ignored, so a typo never stops monitoring.
 */
static int reload(struct monitor_state *m, struct config *cfg, struct soil_config *soil,
                  struct daylight_config *day, struct fusion_config *fusion)
{
    struct config c;
    struct soil_config s;
    struct daylight_config d;
    struct fusion_config f;
    char why[160] = "", text[240], line[LOG_LINE_MAX];
    uint64_t *counter = &g_cnt.config_reloaded;
    if (config_load_full(CONFIG_PATH, &c, &s, &d, &f, why, sizeof why) != CONFIG_OK) {
        snprintf(text, sizeof text, "CONFIG reload failed: %s; keeping previous settings", why);
        counter = &g_cnt.config_rejected;
    } else {
        *cfg = c;
        *soil = s;
        *day = d;
        *fusion = f;
        char opt[FIXED4_STR_LEN], a[8], b[8], win[20] = "off";
        if (d.enabled)
            snprintf(win, sizeof win, "%s-%s", daylight_format_hhmm(d.sunrise_min, a, sizeof a),
                     daylight_format_hhmm(d.sunset_min, b, sizeof b));
        snprintf(text, sizeof text, "CONFIG reloaded interval=%d optimal=%s soil_backend=%s day=%s",
                 c.interval_s, fixed4_format(c.optimal_light, opt, sizeof opt),
                 s.backend == SOIL_BACKEND_GPIO ? "gpio" : "i2c", win);
    }
    log_format_note(line, sizeof line, g_hooks.now(), text);
    return emit_count(m, line, counter);
}

enum monitor_result monitor_run(struct monitor_state *m, const struct config *cfg_in,
                                const struct soil_config *soil_in,
                                const struct daylight_config *day_in)
{
    /* Local copies, so a reload can replace them mid-run. */
    struct config cfg_v = *cfg_in;
    struct soil_config soil_v = *soil_in;
    struct daylight_config day_v = *day_in;
    const struct config *cfg = &cfg_v;
    const struct soil_config *soil_cfg = &soil_v;
    const struct daylight_config *day = &day_v;
    struct fusion_config fusion_v = g_fusion_cfg;

    if (!g_started) {
        enum monitor_result res;
        if (startup(m, day, &res) != 0)
            return res;
        if (g_hb.interval_s > 0) {  /* after any RECOVERY line */
            g_hb.next = g_hb.mono() + (int64_t)g_hb.interval_s * NS_PER_S;
            heartbeat_emit(m, "start");
            g_hb.started = true;
        }
    }

    char opt[FIXED4_STR_LEN];
    printf("Monitoring every %d s (optimal %s), logging to %s\n"
           "Press Ctrl-C to return to the menu.\n",
           cfg->interval_s, fixed4_format(cfg->optimal_light, opt, sizeof opt),
           m->log.path);
    if (day->enabled) {
        /* A wrong clock is a failure mode of this feature: record what we see. */
        char line[LOG_LINE_MAX];
        log_format_clock(line, sizeof line, g_hooks.now());
        if (emit(m, line) != 0)
            return MONITOR_E_IO;
    }
    save_state(m, true, g_hooks.now());  /* running=1 before the first capture */
    g_prev_tick = 0;  /* time spent at the menu is not a clock step */
    fusion_state_init(&g_fusion);  /* debounce restarts with each run */
    if (g_hub_mode)  /* the hub waits for its first tick here, where a stop exits cleanly */
        g_hooks.sleep_s(0);

    for (;;) {
        if (sig_pending())
            break;
        if (sig_take_reload() && reload(m, &cfg_v, &soil_v, &day_v, &fusion_v) != 0)
            return MONITOR_E_IO;

        fixed4_t level = 0;
        char why[160];
        char line[LOG_LINE_MAX];
        struct metrics_inproc mi = { .t_sched = metrics_stamp() };  /* --metrics only */
        mi.cam_start = mi.t_sched;
        int rc = g_hooks.camera(&level, CAM_TIMEOUT_MS, sig_flag(), why, sizeof why);
        mi.cam_done = metrics_stamp();
        time_t now = g_hooks.now();

        if (g_prev_tick != 0 && clock_stepped(g_prev_tick, now, cfg->interval_s)) {
            log_format_event_clock(line, sizeof line, now, "STEPPED",
                                   (int64_t)now - g_prev_tick);
            if (emit_count(m, line, &g_cnt.clock_events) != 0)
                return MONITOR_E_IO;
        }
        g_prev_tick = now;

        /* Day/night mode adds daytime readings to the average itself. */
        if (rc == CAM_OK && !day->enabled && light_stats_add(&m->stats, level) != 0) {
            snprintf(why, sizeof why, "reading out of range or history full");
            rc = CAM_E_IMAGE;
        }
        struct daylight_tick dt = { 0 };
        if (day->enabled && daylight_step(&g_day, day, &m->stats, cfg->optimal_light,
                                          cfg->interval_s, local_clock(now),
                                          rc == CAM_OK, level, &dt) != 0) {
            snprintf(why, sizeof why, "reading out of range or history full");
            rc = CAM_E_IMAGE;
        }
        bool light_more = false;  /* this line's light verdict is NEEDS MORE LIGHT */
        if (rc == CAM_OK && day->enabled) {
            fixed4_t avg;
            bool have_avg = light_stats_avg(&m->stats, &avg) == 0;
            light_more = dt.verdict == DAYLIGHT_V_MORE;
            log_format_reading_str(line, sizeof line, now, level, have_avg ? &avg : NULL,
                                   daylight_verdict_str(dt.verdict));
        } else if (rc == CAM_OK) {
            fixed4_t avg = level;
            light_stats_avg(&m->stats, &avg);  /* count >= 1 here */
            enum light_verdict lv = light_verdict(avg, cfg->optimal_light, LIGHT_DEADBAND);
            light_more = lv == VERDICT_MORE;
            log_format_reading(line, sizeof line, now, level, avg, lv);
        } else {
            log_format_failure(line, sizeof line, now, why);
        }

        /* Independent of the camera: either sensor can fail alone. */
        bool soil_ok, soil_aborted, have_moisture = false;
        fixed4_t moisture = 0;
        const char *soil_verdict = NULL;
        char swhy[128];
        mi.soil_start = metrics_stamp();
        if (soil_cfg->backend == SOIL_BACKEND_GPIO) {
            soil_state_t soil = SOIL_WET;
            int soil_rc = g_soil_gpio(&soil);
            log_append_soil(line, sizeof line, soil_rc, soil);
            soil_ok = soil_rc == SOIL_OK;
            soil_verdict = soil_verdict_str(soil);
            soil_aborted = soil_rc == SOIL_E_ABORTED;
            snprintf(swhy, sizeof swhy, "%s", soil_strerror(soil_rc));
        } else {
            struct soil_i2c_reading r;
            int soil_rc = g_hooks.soil_i2c(&m->soil_id_checked, soil_cfg->dry_raw,
                                           soil_cfg->wet_raw, &r, swhy, sizeof swhy);
            if (soil_rc == SOIL_I2C_OK) {
                soil_verdict = soil_i2c_verdict(r.moisture, soil_cfg->optimal,
                                                SOIL_I2C_DEADBAND);
                have_moisture = true;
                moisture = r.moisture;
                log_append_soil_i2c(line, sizeof line, NULL, &r, soil_verdict);
            } else
                log_append_soil_i2c(line, sizeof line, swhy, NULL, NULL);
            soil_ok = soil_rc == SOIL_I2C_OK;
            soil_aborted = soil_rc == SOIL_I2C_E_ABORTED;
        }
        mi.soil_done = metrics_stamp();
        /* Failure lines get no daylight fields; the tick still counted as zero. */
        if (day->enabled && rc == CAM_OK)
            log_append_daylight(line, sizeof line, dt.now, g_day.today_s, day->light_tenths);

        /* Fusion: decisions from both sensors, appended at the very end. */
        char events[3][LOG_LINE_MAX];  /* plant, watering, drying=FAST */
        uint64_t *event_cnt[3];
        int n_events = 0;
        if (fusion_v.enabled) {
            struct daylight_clock lc = local_clock(now);
            struct fusion_input in = {
                .light_ok = rc == CAM_OK,
                .light = fusion_light_class(level, cfg->optimal_light, day, lc.minutes),
                .light_needs_more = light_more,
                .soil = FUSION_SOIL_OK,
            };
            in.soil_ok = soil_ok && fusion_soil_class(soil_verdict, &in.soil) == 0;
            bool changed;
            enum plant_status was;
            enum plant_status ps = fusion_step(&g_fusion, &in, &changed, &was);
            log_append_plant(line, sizeof line, plant_status_str(ps));
            char text[96];
            if (changed) {
                snprintf(text, sizeof text, "EVENT plant=%s was=%s", plant_status_str(ps),
                         plant_status_str(was));
                event_cnt[n_events] = &g_cnt.plant_changes;
                log_format_note(events[n_events++], LOG_LINE_MAX, now, text);
            }
        } else {
            fusion_state_init(&g_fusion);  /* switched back on later: no stale EVENT */
        }
        /* Phase B, only when attached: its own step, its own EVENT, and a
         * suffix after the finished Phase A line. */
        if (fusion_v.enabled && g_dry_attached) {
            struct daylight_clock lc = local_clock(now);
            char text[128];
            struct dry_input din = {
                .now = (int64_t)now, .local = lc, .day = day, .interval_s = cfg->interval_s,
                .light_ok = rc == CAM_OK,
                .light = fusion_light_class(level, cfg->optimal_light, day, lc.minutes),
                .soil_ok = soil_ok && have_moisture, .moisture = moisture,
            };
            struct dry_result dres;
            struct dry_state before = g_dry;
            dry_update(&g_dry, &din, &dres);
            if (dres.watering) {
                char rise[FIXED4_STR_LEN];
                snprintf(text, sizeof text, "EVENT watering detected rise=%s",
                         fixed4_format(dres.rise, rise, sizeof rise));
                event_cnt[n_events] = &g_cnt.watering;
                log_format_note(events[n_events++], LOG_LINE_MAX, now, text);
            }
            struct explain_result xr;
            if (g_explain_attached) {
                explain_step(&g_explain, &before, &din, &xr);
                if (xr.outcome == EXPLAIN_FAST) {
                    event_cnt[n_events] = &g_cnt.drying_fast;
                    log_format_note(events[n_events++], LOG_LINE_MAX, now,
                                    explain_event_text(&xr, text, sizeof text));
                }
            }
            struct dry_eta_input ein = {
                .day = day, .minutes = lc.minutes, .soil_ok = din.soil_ok,
                .moisture = moisture, .optimal_soil = soil_cfg->optimal,
                .light_today_s = g_day.today_s,
            };
            struct dry_eta eta;
            fixed4_t rb, ro;
            char etabuf[24];
            dry_eta(&g_dry, &ein, &eta);
            bool rb_ok = dry_rate(&g_dry.bucket[DRY_BRIGHT], &rb);
            bool ro_ok = dry_rate(&g_dry.bucket[DRY_OTHER], &ro);
            log_append_drying(line, sizeof line, dry_eta_format(&eta, etabuf, sizeof etabuf),
                              rb_ok ? &rb : NULL, ro_ok ? &ro : NULL);
        }
        if (dt.summary) {
            char sum[LOG_LINE_MAX];
            log_format_day_summary(sum, sizeof sum, now, dt.summary_s, day->light_tenths,
                                   dt.summary_met);
            if (emit_count(m, sum, &g_cnt.day_summaries) != 0)
                return MONITOR_E_IO;
        }
        if (emit_count(m, line, &g_cnt.ticks) != 0)
            return MONITOR_E_IO;
        g_cnt.light_err += rc != CAM_OK;  /* this tick line says ERROR capture failed */
        g_cnt.soil_err += !soil_ok;       /* ...and soil=ERROR(...) */
        for (int i = 0; i < n_events; i++)
            if (emit_count(m, events[i], event_cnt[i]) != 0)
                return MONITOR_E_IO;

        /* Our own Ctrl-C/SIGTERM is not a sensor fault. */
        if (rc != CAM_E_ABORTED
            && track(m, &g_cam, "camera", rc == CAM_OK, now, why) != 0)
            return MONITOR_E_IO;
        if (!soil_aborted && track(m, &g_soil, "soil", soil_ok, now, swhy) != 0)
            return MONITOR_E_IO;
        save_state(m, true, now);
        metrics_inproc_tick(&mi, rc, soil_ok ? 0 : -1);

        if (rc == CAM_E_ABORTED)
            break;
        if (g_hb.interval_s > 0 && !g_hub_mode)
            heartbeat_sleep(m, cfg->interval_s);
        else
            g_hooks.sleep_s(cfg->interval_s);
    }

    if (g_hb.started)
        heartbeat_emit(m, "stop");  /* before running=0 */
    save_state(m, false, g_hooks.now());  /* clean stop: running=0 */
    return stop_result();
}
