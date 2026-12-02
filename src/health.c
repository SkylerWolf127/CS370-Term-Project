#include "health.h"

#include <stdio.h>

void health_init(struct sensor_health *h)
{
    h->state = SENSOR_OK;
    h->fails = 0;
    h->lost_at = 0;
    h->reason[0] = '\0';
}

enum health_event health_update(struct sensor_health *h, bool ok, time_t now,
                                const char *reason, int64_t *down_for)
{
    if (ok) {
        h->fails = 0;
        if (h->state != SENSOR_LOST)
            return HEALTH_NONE;
        h->state = SENSOR_OK;
        if (down_for)
            *down_for = (int64_t)now - (int64_t)h->lost_at;
        return HEALTH_RECOVERED;
    }
    snprintf(h->reason, sizeof h->reason, "%s", reason ? reason : "unknown");
    if (h->fails < SENSOR_LOST_AFTER)  /* saturate: no overflow over a long outage */
        h->fails++;
    if (h->state == SENSOR_OK && h->fails >= SENSOR_LOST_AFTER) {
        h->state = SENSOR_LOST;
        h->lost_at = now;
        return HEALTH_LOST;
    }
    return HEALTH_NONE;
}
