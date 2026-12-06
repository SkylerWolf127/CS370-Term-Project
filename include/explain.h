#ifndef PLANTSENSE_EXPLAIN_H
#define PLANTSENSE_EXPLAIN_H

/*
 * "Drying faster than this light explains." Hour-long tumbling windows of
 * the drying model's intervals, each judged against the long-run rate for
 * the light it had. The same drop in a bright window is judged against the
 * bright bucket, so it is normal there and suspicious in dim light.
 *
 * Possible causes are drainage, heat or a loose sensor. The EVENT line
 * names them but cannot tell them apart: it is a prompt to go and look.
 *
 * Pure: no I/O, no clock reads, no globals. Opt-in, apart from the drying
 * model's own state, which it only reads. Not persisted: a restart starts
 * a fresh window (the gap would fail the coverage rule anyway).
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "dry_model.h"

#define EXPLAIN_WINDOW_S  3600
#define EXPLAIN_BRIGHT_PCT 75               /* bright seconds >= 75 % -> BRIGHT */
#define EXPLAIN_COVER_PCT  80               /* valid seconds < 80 % -> discard */
#define FAST_FACTOR        2
#define FAST_MIN_RATE      ((fixed4_t)20000) /* 2.0000 %/h */

struct explain_state {
    bool open;
    int64_t win;                           /* window number: end time is (win + 1) * 3600 */
    struct dry_bucket base[DRY_CLASSES];   /* long-run buckets before this window */
    int64_t drop;                          /* 0.0001 points */
    int64_t valid_s;
    int64_t bright_s;
    bool tainted;                          /* watering or settle period inside */
};

enum explain_outcome {
    EXPLAIN_NONE,          /* no window closed this tick */
    EXPLAIN_LOW_COVERAGE,  /* closed, discarded */
    EXPLAIN_WATERING,      /* closed, discarded */
    EXPLAIN_NO_BASELINE,   /* closed, that class's long-run rate not valid yet */
    EXPLAIN_NORMAL,        /* closed, judged, nothing to report */
    EXPLAIN_FAST,          /* closed, write the EVENT */
};

struct explain_result {
    enum explain_outcome outcome;
    enum dry_class light;  /* the window's class (from EXPLAIN_NO_BASELINE on) */
    fixed4_t rate;         /* the window's rate */
    fixed4_t expected;     /* the long-run rate it was judged against */
};

void explain_state_init(struct explain_state *ex);

/*
 * One tick. `before` is the drying model's state from BEFORE dry_update
 * ran for this tick; `in` is the same input dry_update got. Closes a
 * window when this tick ends it (an interval ending exactly on the hour)
 * or has moved past it (a missed boundary).
 */
void explain_step(struct explain_state *ex, const struct dry_state *before,
                  const struct dry_input *in, struct explain_result *out);

/* "EVENT drying=FAST rate=5.2000%/h expected=1.9000%/h light=OTHER
 * maybe=drainage,heat,loose-sensor". Returns buf. */
char *explain_event_text(const struct explain_result *r, char *buf, size_t len);

#endif
