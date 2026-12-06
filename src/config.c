#define _POSIX_C_SOURCE 200809L

#include "config.h"

#include <ctype.h>
#include <stdarg.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "durable.h"

void config_defaults(struct config *cfg)
{
    cfg->interval_s = CONFIG_INTERVAL_DEFAULT;
    cfg->optimal_light = CONFIG_OPTIMAL_DEFAULT;
}

void config_soil_defaults(struct soil_config *soil)
{
    soil->backend = SOIL_BACKEND_I2C;
    soil->dry_raw = CONFIG_SOIL_DRY_DEFAULT;
    soil->wet_raw = CONFIG_SOIL_WET_DEFAULT;
    soil->optimal = CONFIG_SOIL_OPTIMAL_DEFAULT;
}

/* Whole decimal number in [min, max], surrounding whitespace allowed. */
static int parse_whole(const char *s, long min, long max, long *out)
{
    if (!s || !out)
        return -1;
    while (isspace((unsigned char)*s))
        s++;
    if (!isdigit((unsigned char)*s))
        return -1;
    long v = 0;
    for (; isdigit((unsigned char)*s); s++) {
        v = v * 10 + (*s - '0');
        if (v > max)
            return -1;
    }
    while (isspace((unsigned char)*s))
        s++;
    if (*s != '\0' || v < min)
        return -1;
    *out = v;
    return 0;
}

int config_parse_interval(const char *s, int *out)
{
    long v;
    if (!out || parse_whole(s, CONFIG_INTERVAL_MIN, CONFIG_INTERVAL_MAX, &v) != 0)
        return -1;
    *out = (int)v;
    return 0;
}

int config_parse_soil_raw(const char *s, int32_t *out)
{
    long v;
    if (!out || parse_whole(s, 0, CONFIG_SOIL_RAW_MAX, &v) != 0)
        return -1;
    *out = (int32_t)v;
    return 0;
}

int config_parse_backend(const char *s, enum soil_backend *out)
{
    if (!s || !out)
        return -1;
    while (isspace((unsigned char)*s))
        s++;
    size_t n = strlen(s);
    while (n > 0 && isspace((unsigned char)s[n - 1]))
        n--;
    if (n == 3 && strncmp(s, "i2c", 3) == 0)
        *out = SOIL_BACKEND_I2C;
    else if (n == 4 && strncmp(s, "gpio", 4) == 0)
        *out = SOIL_BACKEND_GPIO;
    else
        return -1;
    return 0;
}

static char *trim(char *s)
{
    while (isspace((unsigned char)*s))
        s++;
    char *end = s + strlen(s);
    while (end > s && isspace((unsigned char)end[-1]))
        *--end = '\0';
    return s;
}

void config_process_defaults(struct process_config *p)
{
    p->model = PROCESS_MULTI;
}

int config_parse_process_model(const char *s, enum process_model *out)
{
    if (!s || !out)
        return -1;
    while (isspace((unsigned char)*s))
        s++;
    size_t n = strlen(s);
    while (n > 0 && isspace((unsigned char)s[n - 1]))
        n--;
    if (n == 5 && strncmp(s, "multi", 5) == 0)
        *out = PROCESS_MULTI;
    else if (n == 6 && strncmp(s, "inproc", 6) == 0)
        *out = PROCESS_INPROC;
    else
        return -1;
    return 0;
}

static int load_impl(const char *path, struct config *cfg, struct soil_config *soil,
                     struct daylight_config *day, struct fusion_config *fusion,
                     struct process_config *proc, char *why, size_t why_len)
{
    FILE *f = fopen(path, "r");
    if (!f) {
        if (errno == ENOENT) {
            if (cfg)
                config_defaults(cfg);
            if (fusion)
                fusion_config_defaults(fusion);
            if (soil)
                config_soil_defaults(soil);
            if (day)
                daylight_defaults(day);
            if (proc)
                config_process_defaults(proc);
            return CONFIG_OK;
        }
        snprintf(why, why_len, "cannot open: %s", strerror(errno));
        return CONFIG_E_IO;
    }

    struct config tmp;
    struct soil_config stmp;
    struct daylight_config dtmp;
    struct fusion_config ftmp;
    struct process_config ptmp;
    config_process_defaults(&ptmp);
    config_defaults(&tmp);
    config_soil_defaults(&stmp);
    daylight_defaults(&dtmp);
    fusion_config_defaults(&ftmp);
    bool have_rise = false, have_set = false;
    char line[256];
    int lineno = 0;
    int rc = CONFIG_OK;
    while (fgets(line, sizeof line, f)) {
        lineno++;
        if (!strchr(line, '\n') && !feof(f)) {
            snprintf(why, why_len, "line %d: too long", lineno);
            rc = CONFIG_E_MALFORMED;
            break;
        }
        char *s = trim(line);
        if (*s == '\0' || *s == '#')
            continue;
        char *eq = strchr(s, '=');
        if (!eq) {
            snprintf(why, why_len, "line %d: expected key=value", lineno);
            rc = CONFIG_E_MALFORMED;
            break;
        }
        *eq = '\0';
        const char *key = trim(s);
        const char *val = eq + 1;
        int ok;
        if (strcmp(key, "interval_seconds") == 0)
            ok = config_parse_interval(val, &tmp.interval_s) == 0;
        else if (strcmp(key, "optimal_light") == 0)
            ok = light_parse_level(val, &tmp.optimal_light) == 0;
        else if (strcmp(key, "soil_backend") == 0)
            ok = config_parse_backend(val, &stmp.backend) == 0;
        else if (strcmp(key, "soil_dry_raw") == 0)
            ok = config_parse_soil_raw(val, &stmp.dry_raw) == 0;
        else if (strcmp(key, "soil_wet_raw") == 0)
            ok = config_parse_soil_raw(val, &stmp.wet_raw) == 0;
        else if (strcmp(key, "soil_optimal") == 0)
            ok = light_parse_level(val, &stmp.optimal) == 0;
        else if (strcmp(key, "sunrise") == 0)
            ok = (have_rise = daylight_parse_hhmm(val, &dtmp.sunrise_min) == 0);
        else if (strcmp(key, "sunset") == 0)
            ok = (have_set = daylight_parse_hhmm(val, &dtmp.sunset_min) == 0);
        else if (strcmp(key, "light_hours") == 0)
            ok = daylight_parse_hours(val, &dtmp.light_tenths) == 0;
        else if (strcmp(key, "fusion") == 0)
            ok = fusion_parse_onoff(val, &ftmp.enabled) == 0;
        else if (strcmp(key, "process_model") == 0)
            ok = config_parse_process_model(val, &ptmp.model) == 0;
        else {
            snprintf(why, why_len, "line %d: unknown key '%s'", lineno, key);
            rc = CONFIG_E_MALFORMED;
            break;
        }
        if (!ok) {
            snprintf(why, why_len, "line %d: bad value for %s", lineno, key);
            rc = CONFIG_E_MALFORMED;
            break;
        }
    }
    if (rc == CONFIG_OK && stmp.wet_raw <= stmp.dry_raw) {
        snprintf(why, why_len, "soil_wet_raw (%d) must be greater than soil_dry_raw (%d)",
                 (int)stmp.wet_raw, (int)stmp.dry_raw);
        rc = CONFIG_E_MALFORMED;
    }
    if (rc == CONFIG_OK && have_rise != have_set) {
        snprintf(why, why_len, "set both sunrise and sunset, or neither");
        rc = CONFIG_E_MALFORMED;
    }
    if (rc == CONFIG_OK && have_rise && dtmp.sunset_min <= dtmp.sunrise_min) {
        snprintf(why, why_len, "sunset must be later than sunrise (overnight not supported)");
        rc = CONFIG_E_MALFORMED;
    }
    dtmp.enabled = have_rise && have_set;
    if (rc == CONFIG_OK && ferror(f)) {
        snprintf(why, why_len, "read error");
        rc = CONFIG_E_IO;
    }
    fclose(f);
    if (rc == CONFIG_OK) {
        if (cfg)
            *cfg = tmp;
        if (fusion)
            *fusion = ftmp;
        if (soil)
            *soil = stmp;
        if (day)
            *day = dtmp;
        if (proc)
            *proc = ptmp;
    }
    return rc;
}

int config_load_full(const char *path, struct config *cfg, struct soil_config *soil,
                     struct daylight_config *day, struct fusion_config *fusion,
                     char *why, size_t why_len)
{
    return load_impl(path, cfg, soil, day, fusion, NULL, why, why_len);
}

int config_load_process(const char *path, struct process_config *proc,
                        char *why, size_t why_len)
{
    return load_impl(path, NULL, NULL, NULL, NULL, proc, why, why_len);
}

int config_load_settings(const char *path, struct config *cfg, struct soil_config *soil,
                         struct daylight_config *day, char *why, size_t why_len)
{
    return config_load_full(path, cfg, soil, day, NULL, why, why_len);
}

int config_load_all(const char *path, struct config *cfg, struct soil_config *soil,
                    char *why, size_t why_len)
{
    return config_load_settings(path, cfg, soil, NULL, why, why_len);
}

int config_load(const char *path, struct config *cfg, char *why, size_t why_len)
{
    return config_load_settings(path, cfg, NULL, NULL, why, why_len);
}

/* Append to a fixed buffer; *bad is set if anything doesn't fit. */
static void put(char *buf, size_t len, size_t *used, int *bad, const char *fmt, ...)
{
    if (*bad)
        return;
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf + *used, len - *used, fmt, ap);
    va_end(ap);
    if (n < 0 || (size_t)n >= len - *used)
        *bad = 1;
    else
        *used += (size_t)n;
}

/*
 * Atomic via durable_replace (temp file, fsync, rename, fsync dir), so a
 * power cut mid-save leaves either the old or the new complete file.
 */
static int save_impl(const char *path, const struct config *cfg,
                     const struct soil_config *soil, const struct daylight_config *day,
                     const struct fusion_config *fusion, const struct process_config *proc)
{
    char out[1024];
    size_t used = 0;
    int bad = 0;
    char level[FIXED4_STR_LEN], sopt[FIXED4_STR_LEN];
    put(out, sizeof out, &used, &bad,
        "# plantsense settings\ninterval_seconds=%d\noptimal_light=%s\n",
        cfg->interval_s, fixed4_format(cfg->optimal_light, level, sizeof level));
    if (soil) {
        /* See header: anything load_all would reject is omitted, not written. */
        put(out, sizeof out, &used, &bad, "soil_backend=%s\n",
            soil->backend == SOIL_BACKEND_GPIO ? "gpio" : "i2c");
        if (soil->optimal >= 0 && soil->optimal <= LIGHT_LEVEL_MAX)
            put(out, sizeof out, &used, &bad, "soil_optimal=%s\n",
                fixed4_format(soil->optimal, sopt, sizeof sopt));
        if (soil->dry_raw >= 0 && soil->wet_raw > soil->dry_raw
            && soil->wet_raw <= CONFIG_SOIL_RAW_MAX)
            put(out, sizeof out, &used, &bad, "soil_dry_raw=%d\nsoil_wet_raw=%d\n",
                (int)soil->dry_raw, (int)soil->wet_raw);
    }
    if (day) {
        char a[8], b[8], h[16];
        if (day->light_tenths >= LIGHT_HOURS_MIN_TENTHS
            && day->light_tenths <= LIGHT_HOURS_MAX_TENTHS)
            put(out, sizeof out, &used, &bad, "light_hours=%s\n",
                daylight_format_tenths(day->light_tenths, h, sizeof h));
        if (day->enabled && day->sunrise_min >= 0 && day->sunset_min > day->sunrise_min
            && day->sunset_min < DAY_MINUTES)
            put(out, sizeof out, &used, &bad, "sunrise=%s\nsunset=%s\n",
                daylight_format_hhmm(day->sunrise_min, a, sizeof a),
                daylight_format_hhmm(day->sunset_min, b, sizeof b));
    }
    if (fusion)
        put(out, sizeof out, &used, &bad, "fusion=%s\n", fusion->enabled ? "on" : "off");
    if (proc)
        put(out, sizeof out, &used, &bad, "process_model=%s\n",
            proc->model == PROCESS_INPROC ? "inproc" : "multi");
    if (bad || durable_replace(path, out, used) != 0)
        return CONFIG_E_IO;
    return CONFIG_OK;
}

int config_save_full(const char *path, const struct config *cfg,
                     const struct soil_config *soil, const struct daylight_config *day,
                     const struct fusion_config *fusion)
{
    return save_impl(path, cfg, soil, day, fusion, NULL);
}

int config_save_with_process(const char *path, const struct config *cfg,
                             const struct soil_config *soil,
                             const struct daylight_config *day,
                             const struct fusion_config *fusion,
                             const struct process_config *proc)
{
    return save_impl(path, cfg, soil, day, fusion, proc);
}

int config_save_settings(const char *path, const struct config *cfg,
                         const struct soil_config *soil, const struct daylight_config *day)
{
    return config_save_full(path, cfg, soil, day, NULL);
}

int config_save_all(const char *path, const struct config *cfg,
                    const struct soil_config *soil)
{
    return config_save_settings(path, cfg, soil, NULL);
}

int config_save(const char *path, const struct config *cfg)
{
    return config_save_settings(path, cfg, NULL, NULL);
}
