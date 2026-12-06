#ifndef PLANTSENSE_WORKER_H
#define PLANTSENSE_WORKER_H

/*
 * Mechanism E sensor workers: `plantsense --worker camera|soil
 * --incarnation N`, spawned by the supervisor (src/supervisor.c). Each one
 * reads its sensor with the existing driver on its own absolute schedule
 * and sends every reading, good or failed, to the hub as one datagram
 * (ipc.h). It never waits for the other sensor or for the hub.
 */

#include <stdint.h>

#include "config.h"
#include "ipc.h"

#define NS_PER_S ((int64_t)1000000000)

/*
 * The first slot strictly after `now_ns`: anchor + k * period. Pure.
 * Slots are fixed multiples, so the schedule never drifts, and a read that
 * overran several slots resumes at the next future one: missed slots are
 * skipped, never made up in a burst. Every worker uses anchor 0, so the
 * camera and soil slots line up and the hub can pair them.
 */
int64_t next_deadline(int64_t now_ns, int64_t anchor_ns, int64_t period_ns);

/* CLOCK_MONOTONIC in ns. */
int64_t mono_ns(void);

/*
 * Heartbeat on (main.c, production): besides its readings, the worker sends
 * a struct ipc_whb with its own VmRSS at start and then every
 * WORKER_HB_S(hb_s) seconds on its own absolute schedule. 0: off (default).
 */
void worker_set_heartbeat(int hb_s);

/*
 * The worker's whole life. Returns an exit code from exit_codes.h:
 * PS_EXIT_OK after SIGTERM/SIGINT, PS_EXIT_SOCKPATH, PS_EXIT_IO.
 * SIGHUP rereads plantsense.conf (interval, soil backend and calibration);
 * an invalid file keeps the old settings.
 */
int worker_run(enum ipc_sensor sensor, uint32_t incarnation, const struct config *cfg,
               const struct soil_config *soil);

#endif
