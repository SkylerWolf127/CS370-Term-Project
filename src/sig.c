#define _POSIX_C_SOURCE 200809L

#include "sig.h"

#include <stddef.h>

static volatile sig_atomic_t g_signal;

static void on_signal(int signo)
{
    /* Async-signal-safe: a single store, nothing else. */
    if (g_signal != SIGTERM)
        g_signal = signo;
}

int sig_install(void)
{
    struct sigaction sa = { 0 };
    sa.sa_handler = on_signal;
    sa.sa_flags = 0;  /* no SA_RESTART, see header */
    if (sigemptyset(&sa.sa_mask) != 0)
        return -1;
    if (sigaction(SIGINT, &sa, NULL) != 0 || sigaction(SIGTERM, &sa, NULL) != 0)
        return -1;
    return 0;
}

static volatile sig_atomic_t g_reload;

static void on_hup(int signo)
{
    (void)signo;
    g_reload = 1;
}

int sig_install_reload(void)
{
    struct sigaction sa = { 0 };
    sa.sa_handler = on_hup;
    sa.sa_flags = 0;
    if (sigemptyset(&sa.sa_mask) != 0)
        return -1;
    return sigaction(SIGHUP, &sa, NULL) == 0 ? 0 : -1;
}

int sig_reload_pending(void) { return g_reload; }

int sig_take_reload(void)
{
    int r = g_reload;
    g_reload = 0;
    return r;
}

int sig_pending(void) { return g_signal; }
void sig_clear(void) { g_signal = 0; }
const volatile sig_atomic_t *sig_flag(void) { return &g_signal; }
