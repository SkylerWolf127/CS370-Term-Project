#ifndef PLANTSENSE_HUB_H
#define PLANTSENSE_HUB_H

/*
 * Mechanism E hub: `plantsense --hub --incarnation N`, spawned by the
 * supervisor. It runs the EXISTING monitor loop (monitor_run: verdicts,
 * fusion, drying model, day/night, state file, LOST/RECOVERED, RECOVERY,
 * clock checks, EVENT lines) unchanged. Only the source of readings is
 * different: the camera and soil driver hooks are served from a cache of
 * the newest datagram from each worker, so the hub never touches hardware
 * and never blocks on a worker (ppoll with timeouts only).
 *
 * Tick rule:
 *   - A tick fires when a new camera reading arrives, after giving the
 *     soil reading for the same slot (same t_sched; workers share the slot
 *     grid, see next_deadline) until t_sched + TICK_GRACE_S to arrive.
 *   - With no camera reading, a tick fires anyway at last_tick + interval +
 *     TICK_GRACE_S, so a dead camera worker still yields a tick (a failed
 *     camera reading, with a reason) every interval.
 *   - A tick consumes the newest unconsumed reading of each sensor if its
 *     age (since the worker finished it) is <= READING_MAX_AGE_S; otherwise
 *     that sensor fails this tick: "no new reading from soil worker (last
 *     seen 95s ago)". Each reading feeds at most one tick, so averages and
 *     the drying model never count a reading twice.
 *
 * Known gap, by design: the hub does NOT kill hung workers. A worker stuck
 * inside a driver (say an I2C read that never returns) stops sending, so
 * its sensor fails every tick and goes LOST, but it is not restarted,
 * because it has not died and only a death makes the supervisor act.
 */

#include <stdbool.h>
#include <stdint.h>

#include "clockcheck.h"
#include "config.h"
#include "daylight.h"
#include "ipc.h"
#include "monitor.h"

#define TICK_GRACE_S 10
#define READING_MAX_AGE_S(interval_s) (2 * (int64_t)(interval_s) + 10)
#define HUB_MALFORMED_REPORT_S 60  /* at most one EVENT ipc=MALFORMED line per minute */

/* ---- reading cache: pure, the clock is passed in ----------------------- */

struct hub_slot {
    bool seen;            /* any reading from this worker yet (this hub) */
    bool fresh;           /* `msg` not consumed by a tick yet */
    struct ipc_msg msg;   /* the newest reading */
    int64_t t_recv;       /* CLOCK_MONOTONIC ns when it arrived */
    uint64_t received;
    uint64_t superseded;  /* fresh readings replaced before any tick used them */
};

struct hub_cache {
    struct hub_slot slot[IPC_SENSOR_COUNT + 1];  /* indexed by enum ipc_sensor */
};

void hub_cache_init(struct hub_cache *c);

/*
 * Store a validated reading as its sensor's newest. Returns true when its
 * incarnation differs from the previous reading's: that worker restarted.
 */
bool hub_cache_put(struct hub_cache *c, const struct ipc_msg *m, int64_t t_recv);

/*
 * Consume `sensor`'s newest unconsumed reading if now - t_done <= max_age.
 * 0 and *out on success; otherwise -1 and `why` says why, e.g.
 * "no new reading from soil worker (last seen 95s ago)".
 */
int hub_cache_take(struct hub_cache *c, enum ipc_sensor sensor, int64_t now,
                   int64_t max_age_ns, struct ipc_msg *out, char *why, size_t why_len);

struct hub_timing {
    int64_t last_tick;  /* mono ns of the last tick (hub start before the first) */
    int64_t interval_ns;
    int64_t grace_ns;
    int64_t max_age_ns;
};
void hub_timing_set(struct hub_timing *t, int interval_s);

/* The tick rule above. Pure. true: tick now. false: wait until *wake_at. */
bool hub_tick_due(const struct hub_cache *c, const struct hub_timing *t, int64_t now,
                  int64_t *wake_at);

/* ---- worker heartbeats (heartbeat.h): pure ------------------------------ */

struct hub_whb_slot {
    bool seen;
    struct ipc_whb hb;    /* the newest from that worker */
    int64_t t_recv;       /* mono ns when it arrived */
};

/*
 * A slot as the camera(...) / soil(...) part of the hub's heartbeat: NA when
 * never seen or older than stale_ns (3 x WORKER_HB_S), never a guess.
 */
void hub_whb_report(const struct hub_whb_slot *s, const char *name, int64_t now,
                    int64_t stale_ns, struct hb_worker *out);

/* ---- the hub's driver hooks around monitor_run ------------------------- */

/* Where datagrams and monotonic time come from: a socket in production,
 * a script in tests. */
struct hub_io {
    int64_t (*mono_ns)(void);
    /* Until a datagram is readable (1), `deadline` passes (0), or a signal (-1). */
    int (*wait)(int64_t deadline);
    /* ipc_recv-shaped: 1 message, 0 none queued, 2 malformed, -1 error. */
    int (*recv)(struct ipc_msg *out, enum ipc_check *why_bad);
};

/*
 * Point monitor_run's camera, soil (both backends) and sleep hooks at the
 * cache, and turn on monitor hub mode. `now` is the wall clock for tick
 * timestamps. hub_detach restores the real hooks.
 */
void hub_attach(struct monitor_state *mon, const struct hub_io *io, clock_now_fn now,
                int interval_s);
void hub_detach(void);
const struct hub_cache *hub_cache(void);

/*
 * Heartbeat on: a recv that also delivers worker heartbeats, ipc_recv_any
 * shaped (3 = a worker heartbeat in *hb). Call after hub_attach; hub_detach
 * clears it. Without it the hub uses io->recv, exactly as before.
 */
typedef int (*hub_recv_any_fn)(struct ipc_msg *out, struct ipc_whb *hb,
                               enum ipc_check *why_bad);
void hub_set_recv_any(hub_recv_any_fn fn);
const struct hub_whb_slot *hub_whb(enum ipc_sensor sensor);

/*
 * The --hub process: checks that a supervisor holds state/plantsense.lock,
 * binds state/hub.sock, attaches and runs monitor_run. Returns an exit code.
 */
int hub_run(const struct config *cfg, const struct soil_config *soil,
            const struct daylight_config *day, struct monitor_state *mon,
            uint32_t incarnation);

#endif
