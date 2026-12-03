#define _POSIX_C_SOURCE 200809L

#include "service.h"

#include <stdbool.h>
#include <string.h>

#include "proc.h"

/* Value of "Key=value" at the start of a line in `out`, copied to buf. */
static bool show_value(const char *out, const char *key, char *buf, size_t len)
{
    size_t k = strlen(key);
    const char *p = out;
    while (p && *p) {
        if (strncmp(p, key, k) == 0 && p[k] == '=') {
            p += k + 1;
            size_t n = strcspn(p, "\n");
            if (n >= len)
                n = len - 1;
            memcpy(buf, p, n);
            buf[n] = '\0';
            return true;
        }
        p = strchr(p, '\n');
        if (p)
            p++;
    }
    return false;
}

enum svc_state svc_parse_show(const char *out)
{
    char load[32], active[32];
    if (!out || !show_value(out, "LoadState", load, sizeof load)
        || !show_value(out, "ActiveState", active, sizeof active)
        || strcmp(load, "loaded") != 0)
        return SVC_UNAVAILABLE;
    if (strcmp(active, "active") == 0 || strcmp(active, "reloading") == 0)
        return SVC_RUNNING;
    if (strcmp(active, "activating") == 0)
        return SVC_STARTING;
    if (strcmp(active, "failed") == 0)
        return SVC_FAILED;
    return SVC_STOPPED;  /* inactive, deactivating */
}

enum svc_state svc_status(void)
{
    char *const argv[] = { SVC_PROGRAM, "--user", "show", "-p", "LoadState",
                           "-p", "ActiveState", SVC_UNIT, NULL };
    char out[256];
    size_t got = 0;
    /* No abort flag: a stray Ctrl-C must not turn into "not installed". */
    if (proc_run(argv, SVC_TIMEOUT_MS, NULL, out, sizeof out, &got, NULL, 0) != PROC_OK)
        return SVC_UNAVAILABLE;
    return svc_parse_show(out);
}

static int run(const char *verb, const char *flag, char *why, size_t why_len)
{
    char *const with_flag[] = { SVC_PROGRAM, "--user", (char *)verb, (char *)flag,
                                SVC_UNIT, NULL };
    char *const plain[] = { SVC_PROGRAM, "--user", (char *)verb, SVC_UNIT, NULL };
    /* No abort flag: once asked to stop, finish stopping even if Ctrl-C is
     * pressed again. */
    return proc_run(flag ? with_flag : plain, SVC_TIMEOUT_MS, NULL, NULL, 0, NULL,
                    why, why_len) == PROC_OK ? 0 : -1;
}

int svc_start(char *why, size_t why_len) { return run("enable", "--now", why, why_len); }
int svc_stop(char *why, size_t why_len) { return run("disable", "--now", why, why_len); }
int svc_reload(char *why, size_t why_len) { return run("reload", NULL, why, why_len); }
