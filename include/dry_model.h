#ifndef PLANTSENSE_DRY_MODEL_H
#define PLANTSENSE_DRY_MODEL_H

/*
 * How fast the pot dries, learned separately for bright and for other
 * (dim or night) light, and when it will next need water. The same soil
 * reading gives a different forecast depending on the light: a pot in
 * sun dries faster than the same pot in shade.
 *
 * Pure: no I/O, no clock reads, no globals. All moisture values are
 * fixed point in units of 0.0001 percentage points; rates are in units of
 * 0.0001 percentage points per hour. No floating point.
 *
 * This is a first-order estimate. Real drying is not linear in moisture
 * (it slows as the pot dries out) and it depends on temperature, airflow
 * and pot size, none of which we model. Treat the ETA as a hint.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "daylight.h"
#include "fusion.h"
#include "light.h"

#define MAX_GAP_FACTOR   3                       /* dt > 3 x interval: outage/restart/step */
#define WATER_EVENT_RISE ((fixed4_t)80000)       /* 8.0000 points up in one interval */
#define SETTLE_S         1800                    /* drainage after watering, skipped */
#define RATE_WINDOW_S    604800                  /* 7 days: halve a bucket beyond this */
#define MIN_OBS_S        3600                    /* a rate needs an hour of data */
#define ETA_STEP_S       600
#define ETA_MAX_S        (7 * 86400)
#define P_MIN_SEEN_S     3600                    /* less daylight seen: assume p = 1 */

enum dry_class { DRY_BRIGHT = 0, DRY_OTHER = 1, DRY_CLASSES = 2 };

/* Light at one end of an interval. */
enum dry_end { DRY_END_BRIGHT = 0, DRY_END_OTHER = 1, DRY_END_UNKNOWN = 2 };

struct dry_bucket {
    int64_t sum_drop;  /* 0.0001 points; may be negative from noise */
    int64_t sum_s;
};

struct dry_state {
    struct dry_bucket bucket[DRY_CLASSES];
    bool have_prev;            /* last tick had a valid moisture reading */
    fixed4_t prev_moisture;
    int64_t prev_t;            /* epoch seconds */
    enum dry_end prev_light;
    int64_t settle_until;      /* epoch seconds; 0 = none */
    int64_t seen_today_s;      /* daytime seconds with a working camera, today */
    int32_t seen_date;         /* local date seen_today_s belongs to */
};

/* One tick, as monitor.c saw it. */
struct dry_input {
    int64_t now;                          /* epoch seconds */
    struct daylight_clock local;          /* local date and minutes */
    const struct daylight_config *day;
    int interval_s;
    bool light_ok;
    enum fusion_light light;
    bool soil_ok;                         /* false also when there is no moisture
                                           * number (the 1-bit GPIO sensor) */
    fixed4_t moisture;
};

struct dry_result {
    bool watering;    /* write "EVENT watering detected rise=..." */
    fixed4_t rise;
};

enum dry_eta_kind {
    DRY_ETA_NA,        /* no sunrise/sunset, or no moisture reading */
    DRY_ETA_NOW,       /* already at or below the NEEDS WATER threshold */
    DRY_ETA_LEARNING,  /* a bucket has under MIN_OBS_S of data */
    DRY_ETA_NONE,      /* both rates are zero: not drying */
    DRY_ETA_OVER,      /* not within ETA_MAX_S */
    DRY_ETA_AT,        /* in `seconds` */
};

struct dry_eta {
    enum dry_eta_kind kind;
    int64_t seconds;
};

struct dry_eta_input {
    const struct daylight_config *day;
    int minutes;             /* local minutes since midnight, now */
    bool soil_ok;
    fixed4_t moisture;
    fixed4_t optimal_soil;
    int64_t light_today_s;   /* bright seconds today (daylight_state.today_s) */
};

void dry_state_init(struct dry_state *st);

/* Add one interval to a bucket, halving it (round half up) once sum_s
 * exceeds RATE_WINDOW_S. -1 (bucket untouched) on int64 overflow. */
int dry_bucket_add(struct dry_bucket *b, int64_t drop, int64_t dt);

/* Rate in 0.0001 points per hour, clamped at >= 0. False while sum_s <
 * MIN_OBS_S (or on overflow): *rate is then left alone. */
bool dry_rate(const struct dry_bucket *b, fixed4_t *rate);

/* What one tick's interval (previous reading -> this one) is, under the
 * model's rules. dry_update applies it; the Phase C window uses the same. */
enum dry_interval_kind {
    DRY_IV_NONE,      /* no previous reading, soil failed, or gap out of range */
    DRY_IV_WATERING,  /* rise >= WATER_EVENT_RISE */
    DRY_IV_SETTLE,    /* inside the drainage period */
    DRY_IV_SKIP,      /* light unknown or different at the two ends */
    DRY_IV_LEARN,     /* goes into bucket `cls` */
};
struct dry_interval {
    enum dry_interval_kind kind;
    enum dry_class cls;
    int64_t drop;      /* prev - now, 0.0001 points */
    int64_t dt;
    fixed4_t rise;
};
void dry_interval(const struct dry_state *st, const struct dry_input *in,
                  struct dry_interval *out);

/* Advance one tick. */
void dry_update(struct dry_state *st, const struct dry_input *in, struct dry_result *out);

void dry_eta(const struct dry_state *st, const struct dry_eta_input *in, struct dry_eta *out);

/* "6h20m", "now", "learning", "none", "n/a", ">7d". Returns buf. */
char *dry_eta_format(const struct dry_eta *e, char *buf, size_t len);

#endif
