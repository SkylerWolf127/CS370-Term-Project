#define _POSIX_C_SOURCE 200809L

#include "menu.h"

#include <stdio.h>
#include <string.h>

#include "camera.h"
#include "daylight.h"
#include "exit_codes.h"
#include "light.h"
#include "log.h"
#include "sig.h"
#include "soil_i2c.h"
#include "state.h"

enum read_result { READ_OK, READ_TOO_LONG, READ_EOF };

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

static void show_menu(const struct config *cfg, const struct soil_config *soil,
                      const struct daylight_config *day)
{
    char opt[FIXED4_STR_LEN], sopt[FIXED4_STR_LEN], item3[64] = "", win[16], hrs[16];
    if (soil->backend == SOIL_BACKEND_I2C)
        snprintf(item3, sizeof item3, " (0-100)   [%s]",
                 fixed4_format(soil->optimal, sopt, sizeof sopt));
    printf("\n=== plantsense ===\n"
           "1. Set capture interval (seconds)      [%d]\n"
           "2. Set optimal light level (0-100)     [%s]\n"
           "3. Set optimal soil moisture%s\n"
           "4. Show most recent log\n"
           "5. Start monitoring\n"
           "6. Exit\n"
           "7. Calibrate soil sensor\n"
           "8. Set sunrise and sunset              [%s]\n"
           "9. Set optimal light hours per day     [%s h]\n"
           "> ",
           cfg->interval_s, fixed4_format(cfg->optimal_light, opt, sizeof opt), item3,
           day_window(day, win, sizeof win),
           daylight_format_tenths(day->light_tenths, hrs, sizeof hrs));
}

/* The systemd service (plantsense --monitor) holds the lock while it runs. */
static bool service_running(void)
{
    return !monitor_holds_lock() && state_lock_held(LOCK_PATH) == 1;
}

static void save(const struct config *cfg, const struct soil_config *soil,
                 const struct daylight_config *day)
{
    if (config_save_settings(CONFIG_PATH, cfg, soil, day) != CONFIG_OK) {
        fprintf(stderr, "ERROR: could not save %s; setting kept for this run only.\n",
                CONFIG_PATH);
        return;
    }
    printf("Saved.\n");
    if (service_running())
        printf("The background service read its settings at start. Apply this with:\n"
               "  sudo systemctl restart plantsense\n");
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
    if (baseline_capture(camera_measure, CAM_TIMEOUT_MS, sig_flag(), CAM_E_ABORTED,
                         &v, why, sizeof why) != 0) {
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
    if (soil_i2c_measure(&mon->soil_id_checked, soil->dry_raw, soil->wet_raw,
                         &rd, why, sizeof why) != SOIL_I2C_OK) {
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
    if (soil_i2c_measure(&mon->soil_id_checked, soil->dry_raw, soil->wet_raw,
                         &rd, why, sizeof why) != SOIL_I2C_OK) {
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

int menu_run(struct config *cfg, struct soil_config *soil, struct daylight_config *day,
             struct monitor_state *mon)
{
    if (service_running())
        printf("NOTE: the plantsense service is already monitoring in the background.\n"
               "This menu can change settings and show its log (4); it can't start a\n"
               "second monitor (5) while the service runs.\n");
    for (;;) {
        show_menu(cfg, soil, day);
        char buf[64];
        enum read_result r = read_line(buf, sizeof buf);
        if (r == READ_EOF) {
            putchar('\n');
            return PS_EXIT_OK;  /* EOF, Ctrl-C, or SIGTERM at the menu */
        }
        int choice = 0;
        if (r == READ_OK && buf[0] >= '1' && buf[0] <= '9' && buf[1] == '\n')
            choice = buf[0] - '0';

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
            switch (monitor_run(mon, cfg, soil, day)) {
            case MONITOR_STOPPED:   printf("\nMonitoring stopped.\n"); break;
            case MONITOR_TERMINATE: return PS_EXIT_OK;
            case MONITOR_E_CAMERA:  return PS_EXIT_CAMERA;  /* not returned anymore */
            case MONITOR_E_IO:      return PS_EXIT_IO;
            case MONITOR_E_LOCKED:
                /* Stay in the menu: settings and logs still work. (--monitor
                 * exits PS_EXIT_LOCKED instead.) */
                printf("The background service is doing the monitoring. Use 4 to see its log,\n"
                       "or run 'sudo systemctl stop plantsense' to monitor from here instead.\n");
                break;
            }
            break;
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
            fprintf(stderr, "ERROR: choose 1-9.\n");
            break;
        }
    }
}
