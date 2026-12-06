#ifndef PLANTSENSE_MONITOR_H
#define PLANTSENSE_MONITOR_H

#include <stdbool.h>
#include <stdint.h>

#include "clockcheck.h"
#include "config.h"
#include "daylight.h"
#include "health.h"
#include "light.h"
#include "log.h"
#include "soil.h"
#include "soil_i2c.h"

/* Lives for the whole run: one session log, one running average. */
struct monitor_state {
    struct session_log log;
    bool log_open;
    struct light_stats stats;
    bool soil_id_checked;  /* seesaw hardware ID verified this run */
};

enum monitor_result {
    MONITOR_STOPPED,    /* Ctrl-C: back to the menu */
    MONITOR_TERMINATE,  /* SIGTERM: exit cleanly */
    MONITOR_E_CAMERA,   /* never returned anymore: see PS_EXIT_CAMERA */
    MONITOR_E_IO,
    MONITOR_E_LOCKED,   /* another instance holds state/plantsense.lock */
};

/* Same shape as soil_i2c_measure. */
typedef int (*soil_i2c_measure_fn)(bool *id_checked, int32_t dry_raw, int32_t wet_raw,
                                   struct soil_i2c_reading *out, char *why, size_t why_len);

/*
 * Everything the loop touches outside itself, so tests can run the real
 * loop with fakes. Production never calls monitor_set_hooks.
 */
struct monitor_hooks {
    baseline_capture_fn camera;   /* camera_measure */
    soil_i2c_measure_fn soil_i2c; /* soil_i2c_measure */
    clock_now_fn now;             /* time(NULL) */
    clock_sleep_fn sleep_s;       /* signal-aware sleep */
    const char *tmp_dir;          /* CAM_TMP_DIR, for stale image cleanup */
};
/* NULL restores the real hardware hooks. */
void monitor_set_hooks(const struct monitor_hooks *h);

/*
 * Sensor fusion settings (plant=, EVENT plant=). Until this is called the
 * loop runs with fusion off, so callers that predate fusion see exactly
 * the old lines. main.c passes plantsense.conf's value (default on); a
 * SIGHUP reload replaces it for the rest of that monitor_run.
 */
void monitor_set_fusion(const struct fusion_config *f);

/*
 * Attach the drying model (eta=, dry_bright=, dry_other=, EVENT watering,
 * dry_ keys in state/state.txt). Off until called; only main.c attaches it,
 * so callers of the plain loop see exactly the fusion-only lines.
 */
void monitor_attach_dry_model(bool attach);
/* Attach the hourly "EVENT drying=FAST" check (explain.h). Needs the drying
 * model attached too. Off until called; only main.c attaches it. */
void monitor_attach_explain(bool attach);

/*
 * Mechanism E hub (src/hub.c). On: the first monitor_run neither takes
 * state/plantsense.lock (the supervisor holds it) nor removes stale temp
 * images (the camera worker does, under state/hw.lock). Everything else,
 * every line and the state file, is unchanged. Off until called.
 */
void monitor_set_hub_mode(bool on);

/* The GPIO soil backend's read, soil_read()-shaped. NULL restores the real
 * soil_read(&soil_gpioget_ops, ...); the hub swaps in its reading cache. */
typedef int (*monitor_soil_gpio_fn)(soil_state_t *out);
void monitor_set_soil_gpio(monitor_soil_gpio_fn fn);

/* "<timestamp> <text>" into the session log (and stdout), like the loop's
 * own EVENT lines. -1 if the log is not open yet or the write failed. */
int monitor_note(struct monitor_state *m, const char *text);

/* Current camera / soil health (either pointer may be NULL). */
void monitor_health(struct sensor_health *camera, struct sensor_health *soil);

void monitor_init(struct monitor_state *m);
/*
 * The first call per process takes state/plantsense.lock, removes stale
 * temp images, reads state/state.txt and logs a RECOVERY line if the last
 * run ended uncleanly. Every call writes running=1 before the first
 * capture, the state after every tick, and running=0 on a clean stop.
 * `day` disabled -> identical tick lines to before day/night mode.
 */
enum monitor_result monitor_run(struct monitor_state *m, const struct config *cfg,
                                const struct soil_config *soil_cfg,
                                const struct daylight_config *day);
/* True once this process holds state/plantsense.lock. */
bool monitor_holds_lock(void);
/* Closes the session log and releases the lock. */
int monitor_close(struct monitor_state *m);

#endif
