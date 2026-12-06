#ifndef PLANTSENSE_FUSION_H
#define PLANTSENSE_FUSION_H

/*
 * Sensor fusion: decisions that need BOTH the camera and the soil probe
 * (spec 3.1: not "two independent demos stapled together"). The same soil
 * reading means something different depending on the light, and vice versa.
 *
 * Pure: no I/O, no clock reads, no globals. monitor.c gathers the readings
 * and passes them in, along with the time.
 */

#include <stdbool.h>

#include "daylight.h"
#include "light.h"

/* Consecutive qualifying ticks before a status escalates. */
#define STRESS_CONFIRM_TICKS 3
#define ROT_CONFIRM_TICKS    3

/* New settings live here, apart from the older config structs. */
struct fusion_config {
    bool enabled;  /* plantsense.conf: fusion=on|off, default on */
};

enum fusion_light { FUSION_LIGHT_BRIGHT, FUSION_LIGHT_DIM, FUSION_LIGHT_NIGHT };
enum fusion_soil { FUSION_SOIL_NEEDS_WATER, FUSION_SOIL_OK, FUSION_SOIL_TOO_WET };

enum plant_status {
    PLANT_OK,
    PLANT_NEEDS_WATER,
    PLANT_STRESSED,     /* dry AND bright, confirmed */
    PLANT_TOO_WET,
    PLANT_ROT_RISK,     /* wet AND starved of light, confirmed */
    PLANT_UNKNOWN_LIGHT,
    PLANT_UNKNOWN_SOIL,
    PLANT_UNKNOWN_BOTH,
};

/* One tick, as monitor.c saw it. Fields of a failed sensor are ignored. */
struct fusion_input {
    bool light_ok;
    enum fusion_light light;
    bool light_needs_more;  /* the light verdict on this line is NEEDS MORE LIGHT */
    bool soil_ok;
    enum fusion_soil soil;
};

/* The two debounce counters, plus the last status for EVENT lines. */
struct fusion_state {
    int stress_ticks;
    int rot_ticks;
    bool have_status;  /* false: no status yet this run, so no EVENT */
    enum plant_status status;
};

void fusion_config_defaults(struct fusion_config *f);
/* Exactly "on" or "off", surrounding whitespace allowed. 0 ok, -1 rejected. */
int fusion_parse_onoff(const char *s, bool *out);

/*
 * BRIGHT is the day/night code's bright-tick predicate. With day/night mode
 * off there is no NIGHT: BRIGHT or DIM by the predicate alone. `minutes` is
 * local minutes since midnight (ignored when day/night mode is off).
 */
enum fusion_light fusion_light_class(fixed4_t level, fixed4_t optimal,
                                     const struct daylight_config *day, int minutes);

/* Map the existing soil verdict text ("NEEDS WATER" / "TOO WET" / "SOIL OK",
 * from soil_i2c_verdict or soil_verdict_str). 0 ok, -1 unknown text. */
int fusion_soil_class(const char *verdict, enum fusion_soil *out);

void fusion_state_init(struct fusion_state *st);

/*
 * Advance one tick and return the plant status. *changed is set when there
 * was an earlier status this run and it differs; *was then holds it.
 */
enum plant_status fusion_step(struct fusion_state *st, const struct fusion_input *in,
                              bool *changed, enum plant_status *was);

const char *plant_status_str(enum plant_status s);

#endif
