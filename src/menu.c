#define _POSIX_C_SOURCE 200809L

#include "menu.h"

#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

#include "camera.h"
#include "daylight.h"
#include "exit_codes.h"
#include "hwlock.h"
#include "light.h"
#include "log.h"
#include "service.h"
#include "sig.h"
#include "soil_i2c.h"
#include "state.h"
#include "supervisor.h"

enum read_result { READ_OK, READ_TOO_LONG, READ_EOF };

/*
 * True when the background monitor (systemd user unit, deploy/install.sh)
 * is available. Then this menu is its control panel: opening it starts
 * monitoring, 6 leaves it running, 0 or Ctrl-C stops it. When false
 * (not installed, e.g. a dev machine), item 5 monitors in this window as
 * before.
 */
static bool g_svc;

#define WATCH_POLL_MS    500
#define WATCH_TAIL_LINES 10

/* fgets one line; an overlong line is drained and rejected, never split. */
static enum read_result read_line(char *buf, size_t len)
{
    fflush(stdout);
    if (!fgets(buf, (int)len, stdin))
        return READ_EOF;  /* EOF, error, or EINTR from a signal */
    if (!strchr(buf, '\n') && !feof(stdin)) {
        int c;
        while ((c = getchar()) != '\n' && c != EOF)
            ;
        return READ_TOO_LONG;
    }
    return READ_OK;
}

static bool is_word(const char *buf, const char *word)
{
    size_t n = strlen(word);
    return strncmp(buf, word, n) == 0 && buf[n] == '\n';
}

static bool is_blank(const char *buf)
{
    for (; *buf; buf++)
        if (*buf != ' ' && *buf != '\t' && *buf != '\n')
            return false;
    return true;
}

/* "[07:00-17:30]" or "[off]" */
static char *day_window(const struct daylight_config *day, char *buf, size_t len)
{
    char a[8], b[8];
    if (!day->enabled)
        snprintf(buf, len, "off");
    else
        snprintf(buf, len, "%s-%s", daylight_format_hhmm(day->sunrise_min, a, sizeof a),
                 daylight_format_hhmm(day->sunset_min, b, sizeof b));
    return buf;
}

static char *clock_text(int64_t t, const char *fmt, char *buf, size_t len)
{
    time_t tt = (time_t)t;
    struct tm tm;
    if (!localtime_r(&tt, &tm) || strftime(buf, len, fmt, &tm) == 0)
        snprintf(buf, len, "?");
    return buf;
}

/* "MONITORING since 12-02 16:50 | camera OK | soil LOST | last update 17:10:00" */
static void status_text(char *buf, size_t len)
{
    struct run_state st;
    char why[160], a[32], b[32];
    switch (svc_status()) {
    case SVC_RUNNING:
        if (state_load(STATE_PATH, &st, why, sizeof why) == STATE_LOADED && st.running
            && st.started > 0)
            snprintf(buf, len, "MONITORING since %s | camera %s | soil %s | last update %s",
                     clock_text(st.started, "%m-%d %H:%M", a, sizeof a),
                     st.camera_lost ? "LOST" : "OK", st.soil_lost ? "LOST" : "OK",
                     clock_text(st.last_tick, "%H:%M:%S", b, sizeof b));
        else
            snprintf(buf, len, "MONITORING");
        return;
    case SVC_STARTING:
        snprintf(buf, len, "STARTING (or restarting after a crash)");
        return;
    case SVC_FAILED:
        snprintf(buf, len, "MONITOR FAILED: see journalctl --user -u plantsense");
        return;
    case SVC_STOPPED:
        snprintf(buf, len, "NOT MONITORING");
        return;
    case SVC_UNAVAILABLE:
        break;
    }
    snprintf(buf, len, "monitor service unreachable");
}

/*
 * process_model=multi: "workers: hub up | camera up, 2 restarts (last
 * killed(9)) | soil restarting", from state/supervisor.txt. False when
 * there is no live supervisor (in-process model, or a stale file).
 */
static bool workers_text(char *buf, size_t len)
{
    FILE *f = fopen(SUP_STATUS_PATH, "r");
    if (!f)
        return false;
    char line[256];
    size_t used = 0;
    bool alive = false;
    buf[0] = '\0';
    while (fgets(line, sizeof line, f)) {
        int pid, restarts;
        char name[16], state[16], last[32];
        if (sscanf(line, "supervisor pid=%d", &pid) == 1) {
            char path[64], comm[32] = "";
            snprintf(path, sizeof path, "/proc/%d/comm", pid);
            FILE *c = fopen(path, "r");
            if (c) {
                alive = fgets(comm, sizeof comm, c) && strcmp(comm, "ps-super\n") == 0;
                fclose(c);
            }
            continue;
        }
        if (sscanf(line, "child=%15s pid=%d state=%15s started_at=%*d incarnation=%*u"
                         " restarts=%d last_exit=%31s", name, &pid, state, &restarts, last) != 5)
            continue;
        char one[96];
        const char *st = strcmp(state, "running") == 0   ? "up"
                       : strcmp(state, "waiting") == 0 ? "restarting" : "stopped";
        if (restarts > 0)
            snprintf(one, sizeof one, "%s%s %s, %d restart%s (last %s)", used ? " | " : "",
                     name, st, restarts, restarts == 1 ? "" : "s", last);
        else
            snprintf(one, sizeof one, "%s%s %s", used ? " | " : "", name, st);
        int n = snprintf(buf + used, len - used, "%s", one);
        if (n > 0 && (size_t)n < len - used)
            used += (size_t)n;
    }
    fclose(f);
    return alive && used > 0;
}

static void show_menu(const struct config *cfg, const struct soil_config *soil,
                      const struct daylight_config *day)
{
    char opt[FIXED4_STR_LEN], sopt[FIXED4_STR_LEN], item3[64] = "", win[16], hrs[16];
    char status[160] = "", workers[200] = "";
    if (soil->backend == SOIL_BACKEND_I2C)
        snprintf(item3, sizeof item3, " (0-100)   [%s]",
                 fixed4_format(soil->optimal, sopt, sizeof sopt));
    if (g_svc) {
        char s[140];
        status_text(s, sizeof s);
        snprintf(status, sizeof status, "  [%s]", s);
        char w[180];
        if (svc_status() == SVC_RUNNING && workers_text(w, sizeof w))
            snprintf(workers, sizeof workers, "  [workers: %s]\n", w);
    }
    printf("\n=== plantsense ===%s\n"
           "%s"
           "1. Set capture interval (seconds)      [%d]\n"
           "2. Set optimal light level (0-100)     [%s]\n"
           "3. Set optimal soil moisture%s\n"
           "4. Show most recent log\n"
           "%s"
           "7. Calibrate soil sensor\n"
           "8. Set sunrise and sunset              [%s]\n"
           "9. Set optimal light hours per day     [%s h]\n"
           "%s"
           "> ",
           status, workers, cfg->interval_s, fixed4_format(cfg->optimal_light, opt, sizeof opt), item3,
           g_svc ? "5. Watch live readings\n6. Exit (monitoring keeps running)\n"
                 : "5. Start monitoring\n6. Exit\n",
           day_window(day, win, sizeof win),
           daylight_format_tenths(day->light_tenths, hrs, sizeof hrs),
           g_svc ? "0. Exit and stop monitoring\n" : "");
}

/* Without the service: is some other `plantsense --monitor` holding the lock? */
static bool other_monitor_running(void)
{
    return !monitor_holds_lock() && state_lock_held(LOCK_PATH) == 1;
}

static void save(const struct config *cfg, const struct soil_config *soil,
                 const struct daylight_config *day)
{
    /* fusion= is set in the file only, never in the menu: keep what is on
     * disk now (a hand edit since start-up included), default if unreadable. */
    struct fusion_config fusion;
    struct process_config proc;  /* process_model=: file only too */
    char fwhy[160];
    fusion_config_defaults(&fusion);
    config_process_defaults(&proc);
    config_load_full(CONFIG_PATH, NULL, NULL, NULL, &fusion, fwhy, sizeof fwhy);
    config_load_process(CONFIG_PATH, &proc, fwhy, sizeof fwhy);
    if (config_save_with_process(CONFIG_PATH, cfg, soil, day, &fusion, &proc) != CONFIG_OK) {
        fprintf(stderr, "ERROR: could not save %s; setting kept for this run only.\n",
                CONFIG_PATH);
        return;
    }
    printf("Saved.\n");
    char why[160] = "";
    if (g_svc && svc_status() == SVC_RUNNING) {
        if (svc_reload(why, sizeof why) == 0)
            printf("Applied to the running monitor.\n");
        else
            fprintf(stderr, "ERROR: could not tell the monitor to reload: %s\n"
                            "It will use the new setting next time it starts.\n", why);
    } else if (!g_svc && other_monitor_running()) {
        printf("Another plantsense --monitor is running; it uses this after a restart.\n");
    }
}

/* Returns false on EOF/signal so the caller can shut down. */
static bool set_interval(struct config *cfg, const struct soil_config *soil,
                         const struct daylight_config *day)
{
    char buf[64];
    printf("Capture interval in seconds (%d-%d): ", CONFIG_INTERVAL_MIN, CONFIG_INTERVAL_MAX);
    enum read_result r = read_line(buf, sizeof buf);
    if (r == READ_EOF)
        return false;
    int v;
    if (r == READ_TOO_LONG || config_parse_interval(buf, &v) != 0) {
        fprintf(stderr, "ERROR: enter a whole number from %d to %d.\n",
                CONFIG_INTERVAL_MIN, CONFIG_INTERVAL_MAX);
        return true;
    }
    cfg->interval_s = v;
    save(cfg, soil, day);
    return true;
}

/* "y"/"n" for a normal save; the full word "yes" when we warned. */
static bool confirm(bool warned, bool *eof)
{
    char buf[16];
    printf(warned ? "Type yes to save it anyway, anything else cancels: " : "Save it? [y/n]: ");
    enum read_result r = read_line(buf, sizeof buf);
    *eof = r == READ_EOF;
    bool ok = r == READ_OK && is_word(buf, warned ? "yes" : "y");
    if (!ok && !*eof)
        printf("Not saved.\n");
    return ok;
}

/*
 * state/hw.lock around a panel reading, so the background monitor's sensor
 * workers never drive the same device at the same time, and the camera
 * worker's stale-image cleanup never deletes our in-flight image. Returns
 * the lock fd, or -1 to go ahead unlocked (no state/ dir we can use).
 */
static int lock_device(enum hw_device dev)
{
    int fd = -1;
    if ((mkdir(STATE_DIR, 0755) != 0 && errno != EEXIST) || hwlock_open(HW_LOCK_PATH, &fd) != 0)
        return -1;
    if (hwlock_try(fd, dev) == 0)
        return fd;
    printf("Waiting for the background monitor to finish its reading...\n");
    fflush(stdout);
    if (hwlock_acquire(fd, dev, sig_flag()) != 0)
        hwlock_close(&fd);  /* Ctrl-C: the read below aborts at once anyway */
    return fd;
}

/* Menu 2 "c": average BASELINE_FRAMES captures in the plant's ideal light. */
static bool capture_baseline(struct config *cfg, const struct soil_config *soil,
                             const struct daylight_config *day)
{
    char buf[16];
    printf("Aim the camera exactly where the plant sits, in the light you consider\n"
           "optimal for it (semi-direct sun). Press Enter to capture %d frames, or\n"
           "type anything else to cancel: ", BASELINE_FRAMES);
    enum read_result r = read_line(buf, sizeof buf);
    if (r == READ_EOF)
        return false;
    if (r != READ_OK || buf[0] != '\n') {
        printf("Cancelled.\n");
        return true;
    }
    printf("Capturing...\n");
    fixed4_t v;
    char why[160];
    /* camera_measure deletes its temp image on every path, and honors the
     * SIGINT/SIGTERM flag mid-capture; baseline_capture checks it between frames. */
    int hw = lock_device(HW_CAMERA);
    int brc = baseline_capture(camera_measure, CAM_TIMEOUT_MS, sig_flag(), CAM_E_ABORTED,
                               &v, why, sizeof why);
    hwlock_close(&hw);
    if (brc != 0) {
        fprintf(stderr, "ERROR: baseline capture failed: %s\n", why);
        return !sig_pending();
    }
    char lv[FIXED4_STR_LEN];
    printf("Baseline light level: %s\n", fixed4_format(v, lv, sizeof lv));
    int w = baseline_warning(v);
    if (w > 0)
        printf("WARNING: the camera is nearly saturated, so this baseline is meaningless\n"
               "until CAM_SHUTTER_US / CAM_GAIN in include/camera.h are lowered.\n");
    else if (w < 0)
        printf("WARNING: that is nearly black. Is the lens covered, or is it dark?\n");
    bool eof;
    if (confirm(w != 0, &eof)) {
        cfg->optimal_light = v;
        save(cfg, soil, day);
    }
    return !eof;
}

static bool set_optimal(struct config *cfg, const struct soil_config *soil,
                        const struct daylight_config *day)
{
    char buf[64];
    printf("Optimal light level (0-100, up to 4 decimals), or c to capture it now: ");
    enum read_result r = read_line(buf, sizeof buf);
    if (r == READ_EOF)
        return false;
    if (r == READ_OK && is_word(buf, "c"))
        return capture_baseline(cfg, soil, day);
    fixed4_t v;
    if (r == READ_TOO_LONG || light_parse_level(buf, &v) != 0) {
        fprintf(stderr, "ERROR: enter a number like 42 or 42.5 between 0 and 100, or c.\n");
        return true;
    }
    cfg->optimal_light = v;
    save(cfg, soil, day);
    return true;
}

/* Menu 3 "c": one median-of-3 reading becomes the optimal moisture. */
static bool capture_soil_optimal(const struct config *cfg, struct soil_config *soil,
                                 const struct daylight_config *day, struct monitor_state *mon)
{
    printf("Reading soil sensor...\n");
    struct soil_i2c_reading rd;
    char why[160], m[FIXED4_STR_LEN];
    int hw = lock_device(HW_SOIL);
    int src = soil_i2c_measure(&mon->soil_id_checked, soil->dry_raw, soil->wet_raw,
                               &rd, why, sizeof why);
    hwlock_close(&hw);
    if (src != SOIL_I2C_OK) {
        fprintf(stderr, "ERROR: soil sensor: %s\n", why);
        return !sig_pending();
    }
    printf("raw=%d moisture=%s%%\n", (int)rd.raw, fixed4_format(rd.moisture, m, sizeof m));
    bool eof;
    if (confirm(false, &eof)) {
        soil->optimal = rd.moisture;
        save(cfg, soil, day);
    }
    return !eof;
}

static bool set_soil_optimal(const struct config *cfg, struct soil_config *soil,
                             const struct daylight_config *day, struct monitor_state *mon)
{
    char buf[64];
    printf("Optimal soil moisture (0-100, up to 4 decimals), or c to use the current reading: ");
    enum read_result r = read_line(buf, sizeof buf);
    if (r == READ_EOF)
        return false;
    if (r == READ_OK && is_word(buf, "c"))
        return capture_soil_optimal(cfg, soil, day, mon);
    fixed4_t v;
    if (r == READ_TOO_LONG || light_parse_level(buf, &v) != 0) {
        fprintf(stderr, "ERROR: enter a number like 42 or 42.5 between 0 and 100, or c.\n");
        return true;
    }
    soil->optimal = v;
    save(cfg, soil, day);
    return true;
}

/* One median reading, then save its raw count as the dry or wet point. */
static bool calibrate(const struct config *cfg, struct soil_config *soil,
                      const struct daylight_config *day, struct monitor_state *mon)
{
    if (soil->backend != SOIL_BACKEND_I2C) {
        fprintf(stderr, "ERROR: calibration needs soil_backend=i2c in %s.\n", CONFIG_PATH);
        return true;
    }
    printf("Reading soil sensor...\n");
    struct soil_i2c_reading rd;
    char why[160];
    int hw = lock_device(HW_SOIL);
    int src = soil_i2c_measure(&mon->soil_id_checked, soil->dry_raw, soil->wet_raw,
                               &rd, why, sizeof why);
    hwlock_close(&hw);
    if (src != SOIL_I2C_OK) {
        fprintf(stderr, "ERROR: soil sensor: %s\n", why);
        return !sig_pending();
    }
    char line[LOG_LINE_MAX] = "";
    log_append_soil_i2c(line, sizeof line, NULL, &rd,
                        soil_i2c_verdict(rd.moisture, soil->optimal, SOIL_I2C_DEADBAND));
    printf("Now:%s\n(calibration: dry=%d wet=%d)\n",
           line, (int)soil->dry_raw, (int)soil->wet_raw);

    char buf[16];
    printf("Save raw=%d as the [d]ry point, [w]et point, or [c]ancel? ", (int)rd.raw);
    enum read_result r = read_line(buf, sizeof buf);
    if (r == READ_EOF)
        return false;
    char c = r == READ_OK && buf[0] != '\0' && buf[1] == '\n' ? buf[0] : '?';
    struct soil_config next = *soil;
    if (c == 'd')
        next.dry_raw = rd.raw;
    else if (c == 'w')
        next.wet_raw = rd.raw;
    else if (c == 'c') {
        printf("Cancelled.\n");
        return true;
    } else {
        fprintf(stderr, "ERROR: enter d, w, or c.\n");
        return true;
    }
    if (next.wet_raw <= next.dry_raw) {
        fprintf(stderr, "ERROR: not saved: the wet point (%d) must be above the dry point (%d).\n"
                        "The sensor reads higher counts in wetter soil. Re-measure, or set the\n"
                        "other point first if it's still at a default.\n",
                (int)next.wet_raw, (int)next.dry_raw);
        return true;
    }
    *soil = next;
    save(cfg, soil, day);
    return true;
}

/* Menu 8. A blank line at either prompt turns day/night mode off. */
static bool set_daylight(const struct config *cfg, const struct soil_config *soil,
                         struct daylight_config *day)
{
    char buf[64], win[16];
    struct daylight_config next = *day;
    printf("Currently: %s. Times are 24-hour local HH:MM, e.g. 07:05.\n",
           day_window(day, win, sizeof win));
    for (int i = 0; i < 2; i++) {
        printf(i == 0 ? "Sunrise (blank line disables day/night mode): "
                      : "Sunset, later than sunrise (blank line disables): ");
        enum read_result r = read_line(buf, sizeof buf);
        if (r == READ_EOF)
            return false;
        if (r == READ_OK && is_blank(buf)) {
            day->enabled = false;
            save(cfg, soil, day);
            printf("Day/night mode is off.\n");
            return true;
        }
        int *dst = i == 0 ? &next.sunrise_min : &next.sunset_min;
        if (r == READ_TOO_LONG || daylight_parse_hhmm(buf, dst) != 0) {
            fprintf(stderr, "ERROR: enter a time as HH:MM, 00:00 to 23:59.\n");
            return true;
        }
    }
    if (next.sunset_min <= next.sunrise_min) {
        fprintf(stderr, "ERROR: sunset must be later than sunrise (overnight is not supported).\n");
        return true;
    }
    next.enabled = true;
    *day = next;
    save(cfg, soil, day);
    return true;
}

/* Menu 9. */
static bool set_light_hours(const struct config *cfg, const struct soil_config *soil,
                            struct daylight_config *day)
{
    char buf[64], hrs[16], win[16];
    printf("Optimal light hours per day, 0.1-24.0, one decimal [now %s h; day %s]: ",
           daylight_format_tenths(day->light_tenths, hrs, sizeof hrs),
           day_window(day, win, sizeof win));
    enum read_result r = read_line(buf, sizeof buf);
    if (r == READ_EOF)
        return false;
    int32_t v;
    if (r == READ_TOO_LONG || daylight_parse_hours(buf, &v) != 0) {
        fprintf(stderr, "ERROR: enter hours like 6 or 6.5, from 0.1 to 24.0.\n");
        return true;
    }
    day->light_tenths = v;
    save(cfg, soil, day);
    if (!day->enabled)
        printf("Note: this only takes effect once sunrise and sunset are set (item 8).\n");
    return true;
}

static void show_latest_log(void)
{
    char path[LOG_PATH_MAX];
    int rc = log_find_newest(LOG_DIR, path, sizeof path);
    if (rc == 1) {
        printf("No session logs yet. Start monitoring (option 5) to make one.\n");
        return;
    }
    printf("--- %s ---\n", rc == 0 ? path : LOG_DIR);
    if (rc != 0 || log_print_file(path, stdout) != 0)
        fprintf(stderr, "ERROR: could not read the most recent log.\n");
    printf("--- end ---\n");
}

/* Where the last `lines` lines of f begin (looks at most 8 KiB back). */
static long tail_offset(FILE *f, int lines)
{
    char buf[8192];
    if (fseek(f, 0, SEEK_END) != 0)
        return 0;
    long end = ftell(f);
    if (end <= 0)
        return 0;
    long start = end > (long)sizeof buf ? end - (long)sizeof buf : 0;
    if (fseek(f, start, SEEK_SET) != 0)
        return 0;
    size_t n = fread(buf, 1, (size_t)(end - start), f);
    int seen = 0;
    for (size_t i = n; i-- > 0;)
        if (buf[i] == '\n' && i + 1 < n && ++seen == lines)
            return start + (long)i + 1;
    return start;
}

/* Menu 5 with the service: follow the newest session log until Ctrl-C. */
static bool watch_live(void)
{
    char status[140];
    status_text(status, sizeof status);
    printf("[%s]\nLive readings. Press Ctrl-C to return to the menu"
           " (monitoring continues).\n", status);
    char cur[LOG_PATH_MAX] = "";
    long off = 0;
    while (!sig_pending()) {
        char path[LOG_PATH_MAX];
        FILE *f = log_find_newest(LOG_DIR, path, sizeof path) == 0 ? fopen(path, "r") : NULL;
        if (f) {
            if (strcmp(path, cur) != 0) {  /* first look, or the monitor restarted */
                printf("--- %s%s ---\n", cur[0] ? "new session: " : "", path);
                off = cur[0] ? 0 : tail_offset(f, WATCH_TAIL_LINES);
                memcpy(cur, path, sizeof cur);
            }
            char buf[1024];
            size_t n;
            if (fseek(f, off, SEEK_SET) == 0)
                while ((n = fread(buf, 1, sizeof buf, f)) > 0) {
                    fwrite(buf, 1, n, stdout);
                    off += (long)n;
                }
            fclose(f);
            fflush(stdout);
        }
        struct timespec nap = { 0, WATCH_POLL_MS * 1000L * 1000L };
        nanosleep(&nap, NULL);  /* EINTR from Ctrl-C ends the wait early */
    }
    if (sig_pending() != SIGINT)
        return false;  /* SIGTERM: leave the menu */
    sig_clear();
    printf("\nBack to the menu (monitoring continues).\n");
    return true;
}

/* Opening the menu starts the background monitor, or attaches to it. */
static void attach(void)
{
    enum svc_state s = svc_status();
    g_svc = s != SVC_UNAVAILABLE;
    if (!g_svc) {
        printf("Note: the background monitor is not installed (see deploy/install.sh),\n"
               "so monitoring runs in this window (item 5).\n");
        return;
    }
    if (s == SVC_RUNNING || s == SVC_STARTING) {
        printf("Monitoring is already running in the background; this menu is attached.\n");
        return;
    }
    char why[160] = "";
    if (svc_start(why, sizeof why) == 0)
        printf("Monitoring started in the background. It keeps running if this window\n"
               "closes; choose 0 (or press Ctrl-C here) to stop it.\n");
    else
        fprintf(stderr, "ERROR: could not start the background monitor: %s\n"
                        "See: journalctl --user -u plantsense\n", why);
}

static int menu_loop(struct config *cfg, struct soil_config *soil,
                     struct daylight_config *day, struct monitor_state *mon, bool *stop)
{
    for (;;) {
        show_menu(cfg, soil, day);
        char buf[64];
        enum read_result r = read_line(buf, sizeof buf);
        if (r == READ_EOF) {
            putchar('\n');
            return PS_EXIT_OK;  /* EOF, Ctrl-C, or SIGTERM at the menu */
        }
        int choice = 0;
        if (r == READ_OK && buf[0] >= '0' && buf[0] <= '9' && buf[1] == '\n')
            choice = buf[0] - '0';
        else
            choice = -1;

        switch (choice) {
        case 1:
            if (!set_interval(cfg, soil, day))
                return PS_EXIT_OK;
            break;
        case 2:
            if (!set_optimal(cfg, soil, day))
                return PS_EXIT_OK;
            break;
        case 3:
            if (soil->backend == SOIL_BACKEND_GPIO)
                fprintf(stderr, "ERROR: soil moisture is not implemented yet\n");
            else if (!set_soil_optimal(cfg, soil, day, mon))
                return PS_EXIT_OK;
            break;
        case 4:
            show_latest_log();
            break;
        case 5:
            if (g_svc) {
                if (!watch_live())
                    return PS_EXIT_OK;
                break;
            }
            switch (monitor_run(mon, cfg, soil, day)) {
            case MONITOR_STOPPED:   printf("\nMonitoring stopped.\n"); break;
            case MONITOR_TERMINATE: return PS_EXIT_OK;
            case MONITOR_E_CAMERA:  return PS_EXIT_CAMERA;  /* not returned anymore */
            case MONITOR_E_IO:      return PS_EXIT_IO;
            case MONITOR_E_LOCKED:
                /* Stay in the menu: settings and logs still work. (--monitor
                 * exits PS_EXIT_LOCKED instead.) */
                printf("Another plantsense is already monitoring. Use 4 to see its log.\n");
                break;
            }
            break;
        case 0:
            *stop = true;
            return PS_EXIT_OK;
        case 6:
            return PS_EXIT_OK;
        case 7:
            if (!calibrate(cfg, soil, day, mon))
                return PS_EXIT_OK;
            break;
        case 8:
            if (!set_daylight(cfg, soil, day))
                return PS_EXIT_OK;
            break;
        case 9:
            if (!set_light_hours(cfg, soil, day))
                return PS_EXIT_OK;
            break;
        default:
            fprintf(stderr, g_svc ? "ERROR: choose 0-9.\n" : "ERROR: choose 1-9.\n");
            break;
        }
    }
}

int menu_run(struct config *cfg, struct soil_config *soil, struct daylight_config *day,
             struct monitor_state *mon)
{
    attach();
    bool stop = false;
    int code = menu_loop(cfg, soil, day, mon, &stop);
    if (!g_svc)
        return code;

    /* Only a deliberate quit stops monitoring: 0, or Ctrl-C. Ctrl-D, a
     * closed terminal (SIGHUP) or a shutdown (SIGTERM) just leave the menu. */
    int signo = sig_pending();
    if (stop || signo == SIGINT) {
        sig_clear();
        printf("Stopping monitoring...\n");
        char why[160] = "";
        if (svc_stop(why, sizeof why) != 0) {
            fprintf(stderr, "ERROR: could not stop the background monitor: %s\n", why);
            return code == PS_EXIT_OK ? PS_EXIT_IO : code;
        }
        printf("Monitoring stopped. It stays off, even after a reboot, until you run\n"
               "./build/plantsense again.\n");
    } else if (signo != SIGTERM) {
        printf("Monitoring keeps running in the background. Run ./build/plantsense to\n"
               "come back, or choose 0 there to stop it.\n");
    }
    return code;
}
