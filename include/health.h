#ifndef PLANTSENSE_HEALTH_H
#define PLANTSENSE_HEALTH_H

/*
 * Per-sensor health: OK or LOST. Pure logic, no clock or I/O; the monitor
 * passes the tick time in. One episode (OK -> LOST -> OK) produces exactly
 * one LOST event and one RECOVERED event.
 *
 * Deliberately no "exit after N failures" and no reboot escalation: a
 * restart cannot reconnect a cable. We keep logging, keep the other sensor
 * running, and retry once per tick until the hardware comes back.
 */

#include <stdbool.h>
#include <stdint.h>
#include <time.h>

/* Consecutive failed ticks before a sensor is declared LOST. */
#define SENSOR_LOST_AFTER 3

#define HEALTH_REASON_MAX 128

enum sensor_state { SENSOR_OK, SENSOR_LOST };

struct sensor_health {
    enum sensor_state state;
    int fails;          /* consecutive failed ticks */
    time_t lost_at;     /* tick time of the LOST transition */
    char reason[HEALTH_REASON_MAX];  /* last failure reason */
};

enum health_event { HEALTH_NONE, HEALTH_LOST, HEALTH_RECOVERED };

void health_init(struct sensor_health *h);

/*
 * Feed one tick's outcome. Returns the event to log, if any. On
 * HEALTH_LOST, h->fails and h->reason describe it; on HEALTH_RECOVERED,
 * *down_for gets the seconds since the LOST transition.
 */
enum health_event health_update(struct sensor_health *h, bool ok, time_t now,
                                const char *reason, int64_t *down_for);

#endif
