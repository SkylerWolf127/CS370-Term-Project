#ifndef PLANTSENSE_STATE_H
#define PLANTSENSE_STATE_H

/*
 * Durable run state, so a restart after a crash or power cut knows what
 * happened. state/state.txt, key=value, rewritten atomically after every
 * tick (durable_replace). Paths are relative to the working directory,
 * like plantsense.conf and logs/.
 *
 *   started=1796229600                 (optional) when this monitor session began
 *   camera=OK                          (optional) camera health: OK or LOST
 *   soil=LOST                          (optional) soil health: OK or LOST
 *   running=1                          1 while monitoring; 0 after a clean stop
 *   last_tick=1796236860               epoch seconds of the last tick
 *   session=session_20261202_160000.txt  file name in logs/
 *   light_date=20261202                local date light_today belongs to (0: none)
 *   light_today=9000                   seconds of bright light that day
 *   light_summary_done=0               DAY SUMMARY already written that day
 *
 * Before all of those, the drying model (dry_model.h), all optional:
 *   dry_b_drop=12000 dry_b_s=7200      bright bucket: drop (0.0001 points), seconds
 *   dry_o_drop=-40 dry_o_s=3600        other (dim + night) bucket
 *   dry_prev=1                         a valid previous moisture reading exists
 *   dry_prev_m=512345 dry_prev_t=...   that reading and its epoch seconds
 *   dry_prev_light=0                   0 bright, 1 other, 2 unknown
 *   dry_settle=0                       epoch seconds the drainage period ends
 *   dry_seen=3600 dry_seen_date=...    daytime seconds seen on that local date
 * (one per line). Missing or bad dry_ keys only reset the model to zero
 * (state_load_dry); they never make the file corrupt for state_load.
 *
 * The optional keys only feed the menu's status line; a file without
 * them still loads (started=0, both OK). They are written first so that
 * truncating the file anywhere always drops a required key.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "dry_model.h"
#include "heartbeat.h"

#define STATE_DIR   "state"
#define STATE_PATH  STATE_DIR "/state.txt"
#define LOCK_PATH   STATE_DIR "/plantsense.lock"
#define STATE_SESSION_MAX 64

struct run_state {
    bool running;
    int64_t last_tick;
    char session[STATE_SESSION_MAX];
    int32_t light_date;
    int64_t light_today_s;
    bool light_summary_done;
    int64_t started;
    bool camera_lost;
    bool soil_lost;
};

enum state_load_result {
    STATE_LOADED,
    STATE_MISSING,   /* no file: first run */
    STATE_CORRUPT,   /* truncated, garbage, or unreadable: treat as unknown */
};

/* Never crashes on bad input. `st` is only written on STATE_LOADED. */
enum state_load_result state_load(const char *path, struct run_state *st,
                                  char *why, size_t why_len);

/* Atomic: temp file, fsync, rename, fsync dir. 0 ok, -1 with errno set. */
int state_save(const char *path, const struct run_state *st);
/* state_save plus the drying model's keys (none when `dry` is NULL). */
int state_save_full(const char *path, const struct run_state *st,
                    const struct dry_state *dry);

/*
 * Heartbeat on: state_save_full plus, first of all (optional keys first, see
 * above), one cnt_<name> key per counter in heartbeat.h and cnt_starts.
 * Written with every per-tick state write and at a clean stop, so a crash
 * loses at most the events since the last tick's write.
 */
int state_save_counters(const char *path, const struct run_state *st,
                        const struct dry_state *dry, const struct hb_counters *c,
                        uint64_t starts);

/*
 * The cnt_ keys from `path`. A missing file or key, or a bad value, gives
 * zero for that counter; a line cut off mid-write or without '=' makes the
 * whole file suspect and gives all zeros. Unknown cnt_ keys are ignored.
 * Never crashes. true only if every counter and cnt_starts loaded.
 */
bool state_load_counters(const char *path, struct hb_counters *c, uint64_t *starts);

/*
 * The drying model from `path`. All dry_ keys present, valid and on whole
 * lines -> true. Otherwise (missing file, old file, corrupt or truncated)
 * -> false and `dry` reset to zero: learning starts over. Never crashes.
 */
bool state_load_dry(const char *path, struct dry_state *dry);

/*
 * flock(LOCK_EX | LOCK_NB) on `path`, creating it if needed. The fd is
 * O_CLOEXEC so camera/gpioget children never inherit the lock.
 * 0 locked (*fd_out set), 1 already held by someone else, -1 error.
 */
int state_lock(const char *path, int *fd_out);
void state_unlock(int *fd);

/*
 * Is someone else (e.g. the systemd service) holding the lock at `path`?
 * 1 yes, 0 no or no lock file. Takes and drops a shared lock to find out,
 * so never call it while this process holds the lock itself.
 */
int state_lock_held(const char *path);

/*
 * Does `path` end in '\n'? 1 yes, 0 no (a partial last line), -1 missing,
 * empty or unreadable. Read-only: never modifies the file.
 */
int state_ends_with_newline(const char *path);

#endif
