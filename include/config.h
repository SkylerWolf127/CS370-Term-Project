#ifndef PLANTSENSE_CONFIG_H
#define PLANTSENSE_CONFIG_H

#include <stddef.h>
#include <stdint.h>

#include "daylight.h"
#include "fusion.h"
#include "light.h"

#define CONFIG_PATH "plantsense.conf"

#define CONFIG_INTERVAL_MIN     5      /* rpicam-still needs a few seconds */
#define CONFIG_INTERVAL_MAX     86400  /* once a day */
#define CONFIG_INTERVAL_DEFAULT 60
#define CONFIG_OPTIMAL_DEFAULT  ((fixed4_t)500000)  /* 50.0000 */

/* Soil calibration, raw seesaw counts (0-4095). Retune with menu item 7. */
#define CONFIG_SOIL_DRY_DEFAULT     200
#define CONFIG_SOIL_WET_DEFAULT     2000
#define CONFIG_SOIL_RAW_MAX         4095
#define CONFIG_SOIL_OPTIMAL_DEFAULT ((fixed4_t)500000)  /* 50.0000 */

enum soil_backend {
    SOIL_BACKEND_I2C = 0,  /* Adafruit STEMMA seesaw, the default */
    SOIL_BACKEND_GPIO,     /* 1-bit comparator via gpioget */
};

struct config {
    int interval_s;
    fixed4_t optimal_light;
};

/* Kept apart from struct config so existing positional initializers stay valid. */
struct soil_config {
    enum soil_backend backend;
    int32_t dry_raw;
    int32_t wet_raw;    /* always > dry_raw once loaded */
    fixed4_t optimal;   /* 0-100, same fixed point as light */
};

/* How --monitor runs (spec 3.2 mechanism E). See src/supervisor.c. */
enum process_model {
    PROCESS_MULTI = 0,  /* default: supervisor + hub + one process per sensor */
    PROCESS_INPROC,     /* the original single-process loop (experiment baseline) */
};

/* Its own struct, like soil_config and fusion_config: older ones stay as they are. */
struct process_config {
    enum process_model model;  /* plantsense.conf: process_model=multi|inproc */
};

enum config_status {
    CONFIG_OK = 0,
    CONFIG_E_IO,
    CONFIG_E_MALFORMED,
};

void config_defaults(struct config *cfg);
void config_soil_defaults(struct soil_config *soil);

/* Whole decimal seconds in [MIN, MAX], surrounding whitespace allowed. */
int config_parse_interval(const char *s, int *out);
/* Whole number 0..CONFIG_SOIL_RAW_MAX, same whitespace rules. */
int config_parse_soil_raw(const char *s, int32_t *out);
/* Exactly "i2c" or "gpio", surrounding whitespace allowed. */
int config_parse_backend(const char *s, enum soil_backend *out);

/*
 * THE loader and saver for production: every setting, every struct.
 * Any struct pointer may be NULL: that part is still validated, then
 * discarded on load, and not written on save.
 *
 * Missing file or key -> defaults and CONFIG_OK. On any error nothing is
 * touched and `why` says which line was bad.
 *
 * File format, one setting per line, '#' comments:
 *   interval_seconds=60
 *   optimal_light=50.0000
 *   soil_backend=i2c          (i2c | gpio)
 *   soil_dry_raw=200
 *   soil_wet_raw=2000         (must be > soil_dry_raw)
 *   soil_optimal=50.0000
 *   sunrise=07:00             (HH:MM local; both or neither; sunset > sunrise.
 *   sunset=17:30               Neither -> day/night mode off)
 *   light_hours=6.0           (0.1-24.0, one decimal)
 *   fusion=on                 (on | off. off: log lines exactly as before fusion)
 *   process_model=multi       (multi | inproc; config file only, never the menu.
 *                              --process-model= on the command line overrides it)
 */
int config_load_full(const char *path, struct config *cfg, struct soil_config *soil,
                     struct daylight_config *day, struct fusion_config *fusion,
                     char *why, size_t why_len);
void config_process_defaults(struct process_config *p);
/* Exactly "multi" or "inproc", surrounding whitespace allowed. 0 ok, -1 rejected. */
int config_parse_process_model(const char *s, enum process_model *out);
/* Only process_model= (every other key still validated). Same rules as
 * config_load_full: missing file or key -> default (multi). */
int config_load_process(const char *path, struct process_config *proc,
                        char *why, size_t why_len);

/* config_load_full without the fusion struct (fusion= is still validated). */
int config_load_settings(const char *path, struct config *cfg, struct soil_config *soil,
                         struct daylight_config *day, char *why, size_t why_len);

/*
 * Write via temp file + rename, so a power cut never leaves half a file.
 * Never writes a file the loader would reject: an invalid calibration pair
 * (wet <= dry) or an invalid sunrise/sunset pair is left out entirely, so
 * the next load uses the defaults for it.
 */
int config_save_full(const char *path, const struct config *cfg,
                     const struct soil_config *soil, const struct daylight_config *day,
                     const struct fusion_config *fusion);
/* config_save_full plus process_model=: what the menu uses, so saving a
 * setting never erases a hand-written process_model line. */
int config_save_with_process(const char *path, const struct config *cfg,
                             const struct soil_config *soil,
                             const struct daylight_config *day,
                             const struct fusion_config *fusion,
                             const struct process_config *proc);
/* config_save_full without fusion=: production must use config_save_full,
 * or a fusion=off line would be erased. */
int config_save_settings(const char *path, const struct config *cfg,
                         const struct soil_config *soil, const struct daylight_config *day);

/*
 * Legacy wrappers, kept ONLY for the existing tests. Production code must
 * use config_load_settings / config_save_settings: the wrappers write
 * fewer keys (config_save_all: no daylight keys; config_save: no soil or
 * daylight keys), so calling them would erase settings. The loaders still
 * validate every key, then discard what they have no struct for.
 * tests/test_daylight.c fails if any src/ file other than config.c calls them.
 */
int config_load_all(const char *path, struct config *cfg, struct soil_config *soil,
                    char *why, size_t why_len);
int config_save_all(const char *path, const struct config *cfg,
                    const struct soil_config *soil);
int config_load(const char *path, struct config *cfg, char *why, size_t why_len);
int config_save(const char *path, const struct config *cfg);

#endif
