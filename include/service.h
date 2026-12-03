#ifndef PLANTSENSE_SERVICE_H
#define PLANTSENSE_SERVICE_H

/*
 * The menu's handle on the background monitor: a per-user systemd unit
 * (deploy/install.sh), driven with `systemctl --user`, so no sudo needed.
 *
 *   start = enable --now   (armed: also comes back at boot after a power cut)
 *   stop  = disable --now  (disarmed: SIGTERM -> clean exit 0, no boot start)
 *   reload                 (SIGHUP: the monitor rereads plantsense.conf)
 *
 * systemctl is found via PATH, so tests can substitute a fake.
 */

#include <stddef.h>

#define SVC_PROGRAM    "systemctl"
#define SVC_UNIT       "plantsense.service"
#define SVC_TIMEOUT_MS 30000  /* stop can take TimeoutStopSec=20 */

enum svc_state {
    SVC_UNAVAILABLE,  /* not installed, or no systemd user manager */
    SVC_STOPPED,
    SVC_STARTING,     /* starting, or waiting RestartSec after a crash */
    SVC_RUNNING,
    SVC_FAILED,
};

/* `systemctl show -p LoadState -p ActiveState` output -> state. Pure. */
enum svc_state svc_parse_show(const char *out);

enum svc_state svc_status(void);
/* 0 ok, -1 with `why` filled in. */
int svc_start(char *why, size_t why_len);
int svc_stop(char *why, size_t why_len);
int svc_reload(char *why, size_t why_len);

#endif
