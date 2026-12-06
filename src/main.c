#define _POSIX_C_SOURCE 200809L

#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "config.h"
#include "exit_codes.h"
#include "menu.h"
#include "monitor.h"
#include "sig.h"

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

int main(int argc, char **argv)
{
    /* No explicit heap use anywhere: images go in a fixed static buffer. */
    setvbuf(stdout, NULL, _IOLBF, 0);

    bool headless = false;
    if (argc == 2 && strcmp(argv[1], "--monitor") == 0) {
        headless = true;
    } else if (argc != 1) {
        usage(stderr);
        return PS_EXIT_USAGE;
    }

    if (sig_install() != 0 || (headless && sig_install_reload() != 0)) {
        perror("plantsense: sigaction");
        return PS_EXIT_IO;
    }
    chdir_to_repo();

    if (headless && access(CONFIG_PATH, F_OK) != 0 && errno == ENOENT)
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

    struct monitor_state mon;
    monitor_init(&mon);
    monitor_set_fusion(&fusion);
    monitor_attach_dry_model(true);
    monitor_attach_explain(true);
    int code = headless ? run_headless(&cfg, &soil, &day, &mon)
                        : menu_run(&cfg, &soil, &day, &mon);
    if (monitor_close(&mon) != 0) {
        fprintf(stderr, "plantsense: closing session log failed\n");
        if (code == PS_EXIT_OK)
            code = PS_EXIT_IO;
    }
    return code;
}
