#ifndef PLANTSENSE_SUPERVISOR_H
#define PLANTSENSE_SUPERVISOR_H

/*
 * Mechanism E supervisor: `plantsense --monitor` (process_model=multi).
 * Team-written restart policy, src/supervisor.c. It spawns the hub and one
 * worker per sensor, restarts any that dies, and does nothing else: no
 * hardware, no log parsing, no heap after start-up.
 *
 *   systemd user unit            restarts the supervisor
 *   └─ plantsense --monitor      ps-super
 *       ├─ plantsense --hub              ps-hub
 *       ├─ plantsense --worker camera    ps-camera
 *       └─ plantsense --worker soil      ps-soil
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

#include "log.h"
#include "state.h"

#define SUP_BACKOFF_MIN_S         1
#define SUP_BACKOFF_MAX_S         30
#define SUP_HEALTHY_S             60  /* ran this long: next restart backs off from the minimum */
#define SUP_TERM_GRACE_WORKERS_S  6   /* SIGTERM -> SIGKILL for the workers */
#define SUP_TERM_GRACE_HUB_S      8   /* then for the hub: 6 + 8 < TimeoutStopSec=20 */

#define SUP_LOG_PATH    LOG_DIR "/supervisor.log"
#define SUP_STATUS_PATH STATE_DIR "/supervisor.txt"

#define SUP_MAX_CHILDREN 3
#define SUP_MAX_ARGS     12
#define SUP_MAX_EXTRA    4

/* ---- restart policy: pure, the clock is passed in -------------------- */

struct sup_policy {
    int64_t backoff_min_ms;
    int64_t backoff_max_ms;
    int64_t healthy_ms;
};
void sup_policy_defaults(struct sup_policy *p);

struct sup_backoff {
    int64_t next_ms;  /* delay the next restart will get */
};
void sup_backoff_init(struct sup_backoff *b, const struct sup_policy *p);
/*
 * A child exited after `uptime_ms`: the delay before restarting it. 1, 2,
 * 4, 8, 16, 30, 30... s with the defaults; a run of at least healthy_ms
 * starts the sequence over. Never gives up.
 */
int64_t sup_backoff_next(struct sup_backoff *b, const struct sup_policy *p, int64_t uptime_ms);

/* A waitpid() status that restarting cannot fix: exit code CONFIG, USAGE,
 * LOCKED or SOCKPATH (exit_codes.h). */
bool sup_exit_is_fatal(int wait_status);
/* "exit(0)", "exit(3)", "killed(9)" */
void sup_format_status(char *buf, size_t len, int wait_status);

/* ---- the process tree ------------------------------------------------- */

struct sup_child_spec {
    const char *name;                 /* "hub", "camera", "soil" */
    bool is_hub;                      /* stopped last */
    const char *path;                 /* for execv */
    const char *argv[SUP_MAX_ARGS];   /* NULL-terminated; "--incarnation N" and
                                       * the extra args are appended */
};

struct sup_config {
    struct sup_child_spec child[SUP_MAX_CHILDREN];
    int n_children;
    const char *extra[SUP_MAX_EXTRA + 1];  /* forwarded to every child, NULL-terminated */
    struct sup_policy policy;
    int64_t grace_workers_ms;
    int64_t grace_hub_ms;
    const char *log_path;
    const char *status_path;
    int64_t run_for_ms;  /* tests: stop as if by SIGTERM after this long; 0 = never */
    int heartbeat_s;     /* >= 1: HEARTBEAT lines in log_path (heartbeat.h); 0 = off */
};

/* Production: hub, camera, soil, each /proc/self/exe with its role flags. */
void sup_config_defaults(struct sup_config *c);

struct sup_child_report {
    pid_t first_pid;
    pid_t last_pid;
    uint32_t incarnation;
    int restarts;
    int last_status;       /* waitpid status of its final exit */
    int stop_rank;         /* 1 = reaped first during shutdown */
};
struct sup_report {
    struct sup_child_report child[SUP_MAX_CHILDREN];
};

/*
 * Spawn, supervise and finally stop the children. Signals: SIGTERM/SIGINT
 * stop (workers first, then the hub), SIGHUP is forwarded to every child.
 * Returns 0 after a signalled stop, a child's fatal exit code, or
 * PS_EXIT_IO if it could not set itself up. Every child is reaped before it
 * returns. `report` may be NULL.
 */
int sup_run(const struct sup_config *c, struct sup_report *report);

/*
 * The --monitor entry point for process_model=multi: names the process
 * ps-super, creates state/ and logs/, takes state/plantsense.lock (exit
 * PS_EXIT_LOCKED if taken), checks the socket path fits (PS_EXIT_SOCKPATH),
 * then sup_run with the defaults and `extra` forwarded. `metrics`: create
 * logs/metrics_<now>.csv and forward --metrics=<that path> as well.
 */
int sup_main(const char *const *extra, bool metrics);
/* sup_main with the soak heartbeat on every `heartbeat_s` seconds (the
 * production entry point; `extra` should forward the same interval). */
int sup_main_hb(const char *const *extra, bool metrics, int heartbeat_s);

#endif
