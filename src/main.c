#define _POSIX_C_SOURCE 200809L

/*
 * Command line. usage() lists only the two public forms; the rest are
 * internal (spawned by the supervisor) or for experiments (--metrics, see
 * include/metrics.h and experiments/README.md), documented here
 * and in scripts/mechanism-e.md:
 *
 *   plantsense                               interactive menu
 *   plantsense --monitor [--process-model=multi|inproc] [--metrics]
 *       headless (systemd). multi (default, or process_model= in
 *       plantsense.conf): the supervisor below. inproc: the original
 *       single-process loop.
 *   plantsense --hub --incarnation N [--process-model=multi] [--metrics=PATH]
 *       the hub: session log, state, verdicts; readings from state/hub.sock
 *   plantsense --worker camera|soil --incarnation N [...same options]
 *       one sensor: reads it on schedule, sends datagrams to the hub
 *
 * Every headless form also takes --heartbeat-s N (N >= 1, default
 * HEARTBEAT_INTERVAL_S = 1800): the soak heartbeat period, so a soak can be
 * rehearsed in seconds on the Pi. The supervisor forwards it to its children.
 * The heartbeat is always on headless and never in the menu (heartbeat.h).
 */

#include <errno.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "config.h"
#include "exit_codes.h"
#include "heartbeat.h"
#include "hub.h"
#include "menu.h"
#include "metrics.h"
#include "monitor.h"
#include "sig.h"
#include "supervisor.h"
#include "worker.h"

/*
 * The menu and the background monitor must see the same plantsense.conf,
 * logs/ and state/, which are relative paths. So when the binary lives at
 * <repo>/build/plantsense, work in <repo> no matter where it was started.
 */
static void chdir_to_repo(void)
{
    char exe[PATH_MAX];
    ssize_t n = readlink("/proc/self/exe", exe, sizeof exe - 1);
    if (n <= 0)
        return;
    exe[n] = '\0';
    char *slash = strrchr(exe, '/');  /* <repo>/build/plantsense */
    if (!slash)
        return;
    *slash = '\0';
    slash = strrchr(exe, '/');       /* <repo>/build */
    if (!slash || strcmp(slash, "/build") != 0)
        return;                      /* installed elsewhere: leave cwd alone */
    *slash = '\0';
    if (exe[0] != '\0' && chdir(exe) != 0)
        fprintf(stderr, "plantsense: WARNING: cannot enter %s: %s\n", exe, strerror(errno));
}

static void usage(FILE *out)
{
    fprintf(out, "usage: plantsense            interactive menu\n"
                 "       plantsense --monitor  headless capture loop (for systemd)\n");
}

/* --monitor: no menu, never reads stdin. SIGTERM/SIGINT -> exit 0. */
static int run_headless(const struct config *cfg, const struct soil_config *soil,
                        const struct daylight_config *day, struct monitor_state *mon)
{
    switch (monitor_run(mon, cfg, soil, day)) {
    case MONITOR_STOPPED:
    case MONITOR_TERMINATE: return PS_EXIT_OK;
    case MONITOR_E_LOCKED:  return PS_EXIT_LOCKED;
    case MONITOR_E_CAMERA:  return PS_EXIT_CAMERA;  /* not returned; see exit_codes.h */
    case MONITOR_E_IO:      return PS_EXIT_IO;
    }
    return PS_EXIT_IO;
}

enum role { ROLE_MENU, ROLE_MONITOR, ROLE_HUB, ROLE_CAMERA, ROLE_SOIL };

struct args {
    enum role role;
    uint32_t incarnation;  /* hub and workers: from the supervisor, >= 1 */
    bool model_set;        /* --process-model= given */
    enum process_model model;
    bool metrics;          /* --metrics (monitor) or --metrics=PATH (hub, workers) */
    const char *metrics_path;
    const char *heartbeat_arg; /* --heartbeat-s N as given, NULL: default */
    int heartbeat_s;
};

/* 0 ok, -1 not a command line we accept. */
static int parse_args(int argc, char **argv, struct args *a)
{
    *a = (struct args){ ROLE_MENU, 0, false, PROCESS_MULTI, false, NULL, NULL,
                        HEARTBEAT_INTERVAL_S };
    if (argc == 1)
        return 0;
    int i = 2;
    if (strcmp(argv[1], "--monitor") == 0) {
        a->role = ROLE_MONITOR;
    } else if (strcmp(argv[1], "--hub") == 0) {
        a->role = ROLE_HUB;
    } else if (strcmp(argv[1], "--worker") == 0 && argc > 2) {
        if (strcmp(argv[2], "camera") == 0)
            a->role = ROLE_CAMERA;
        else if (strcmp(argv[2], "soil") == 0)
            a->role = ROLE_SOIL;
        else
            return -1;
        i = 3;
    } else {
        return -1;
    }
    for (; i < argc; i++) {
        const char *s = argv[i];
        if (strncmp(s, "--process-model=", 16) == 0) {
            if (config_parse_process_model(s + 16, &a->model) != 0)
                return -1;
            a->model_set = true;
        } else if (strcmp(s, "--metrics") == 0 && a->role == ROLE_MONITOR) {
            a->metrics = true;
        } else if (strncmp(s, "--metrics=", 10) == 0 && a->role != ROLE_MONITOR && s[10]) {
            a->metrics = true;
            a->metrics_path = s + 10;
        } else if (strcmp(s, "--heartbeat-s") == 0 && i + 1 < argc) {
            a->heartbeat_arg = argv[++i];
            if (hb_parse_interval(a->heartbeat_arg, &a->heartbeat_s) != 0)
                return -1;
        } else if (strcmp(s, "--incarnation") == 0 && i + 1 < argc && a->role != ROLE_MONITOR) {
            char *end;
            errno = 0;
            unsigned long v = strtoul(argv[++i], &end, 10);
            if (errno != 0 || *end != '\0' || v == 0 || v > UINT32_MAX)
                return -1;
            a->incarnation = (uint32_t)v;
        } else {
            return -1;
        }
    }
    if (a->role != ROLE_MONITOR && a->role != ROLE_MENU && a->incarnation == 0)
        return -1;  /* internal roles come from the supervisor, which always passes it */
    return 0;
}

int main(int argc, char **argv)
{
    /* No explicit heap use anywhere: images go in a fixed static buffer. */
    setvbuf(stdout, NULL, _IOLBF, 0);

    struct args a;
    if (parse_args(argc, argv, &a) != 0) {
        usage(stderr);
        return PS_EXIT_USAGE;
    }
    bool headless = a.role != ROLE_MENU;

    if (sig_install() != 0 || (headless && sig_install_reload() != 0)) {
        perror("plantsense: sigaction");
        return PS_EXIT_IO;
    }
    chdir_to_repo();

    if (a.role == ROLE_MONITOR && access(CONFIG_PATH, F_OK) != 0 && errno == ENOENT)
        fprintf(stderr, "plantsense: WARNING: %s not found; using defaults.\n", CONFIG_PATH);

    struct config cfg;
    struct soil_config soil;
    struct daylight_config day;
    struct fusion_config fusion;
    char why[160] = "";
    if (config_load_full(CONFIG_PATH, &cfg, &soil, &day, &fusion, why, sizeof why)
        != CONFIG_OK) {
        fprintf(stderr, "plantsense: %s: %s\n"
                        "Fix the file or delete it to use defaults.\n",
                CONFIG_PATH, why);
        return PS_EXIT_CONFIG;
    }

    if (a.role == ROLE_MONITOR) {
        struct process_config pc;
        config_process_defaults(&pc);  /* kept if the file changed since the load above */
        config_load_process(CONFIG_PATH, &pc, why, sizeof why);
        if (a.model_set)
            pc.model = a.model;
        if (pc.model == PROCESS_MULTI) {
            const char *extra[] = { "--process-model=multi", NULL, NULL, NULL };
            if (a.heartbeat_arg) {
                extra[1] = "--heartbeat-s";
                extra[2] = a.heartbeat_arg;
            }
            return sup_main_hb(extra, a.metrics, a.heartbeat_s);
        }
    }
    if (a.metrics) {  /* never the menu: parse_args only accepts it headless */
        char path[128];
        if (a.metrics_path)
            snprintf(path, sizeof path, "%s", a.metrics_path);
        else
            metrics_default_path(path, sizeof path, time(NULL));
        if (!a.metrics_path && mkdir(LOG_DIR, 0755) != 0 && errno != EEXIST)
            fprintf(stderr, "plantsense: cannot create %s/: %s\n", LOG_DIR, strerror(errno));
        enum metrics_role r = a.role == ROLE_HUB      ? METRICS_HUB
                            : a.role == ROLE_MONITOR ? METRICS_INPROC : METRICS_WORKER;
        if (metrics_open(path, r, a.metrics_path == NULL) != 0)
            fprintf(stderr, "plantsense: cannot open %s: %s (no metrics)\n", path,
                    strerror(errno));
    }
    if (a.role == ROLE_CAMERA || a.role == ROLE_SOIL) {
        worker_set_heartbeat(a.heartbeat_s);
        return worker_run(a.role == ROLE_CAMERA ? IPC_SENSOR_CAMERA : IPC_SENSOR_SOIL,
                          a.incarnation, &cfg, &soil);
    }

    struct monitor_state mon;
    monitor_init(&mon);
    monitor_set_fusion(&fusion);
    monitor_attach_dry_model(true);
    monitor_attach_explain(true);
    if (headless)  /* hub and in-process --monitor; never the menu */
        monitor_set_heartbeat(a.heartbeat_s);
    int code = a.role == ROLE_HUB ? hub_run(&cfg, &soil, &day, &mon, a.incarnation)
             : headless           ? run_headless(&cfg, &soil, &day, &mon)
                                  : menu_run(&cfg, &soil, &day, &mon);
    if (monitor_close(&mon) != 0) {
        fprintf(stderr, "plantsense: closing session log failed\n");
        if (code == PS_EXIT_OK)
            code = PS_EXIT_IO;
    }
    return code;
}
