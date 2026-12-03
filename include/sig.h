#ifndef PLANTSENSE_SIG_H
#define PLANTSENSE_SIG_H

#include <signal.h>

/*
 * SIGINT/SIGTERM only set a flag; everything else happens in normal code.
 * Handlers are installed without SA_RESTART so blocking calls (fgets,
 * nanosleep) return early with EINTR and the flag gets noticed promptly.
 */
int sig_install(void);

/* 0, SIGINT, or SIGTERM. A pending SIGTERM is never downgraded to SIGINT. */
int sig_pending(void);
void sig_clear(void);

/*
 * --monitor only: SIGHUP sets a separate "reload plantsense.conf" flag
 * (systemctl --user reload sends it). The menu leaves SIGHUP at its
 * default, so closing the terminal just ends the menu.
 */
int sig_install_reload(void);
int sig_reload_pending(void);
/* Test-and-clear: 1 if a reload was requested since the last call. */
int sig_take_reload(void);

/* For code (like camera capture) that just needs "should I abort?". */
const volatile sig_atomic_t *sig_flag(void);

#endif
