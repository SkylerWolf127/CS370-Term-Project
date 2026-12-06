#include "fusion.h"

#include <ctype.h>
#include <string.h>

void fusion_config_defaults(struct fusion_config *f)
{
    f->enabled = true;
}

int fusion_parse_onoff(const char *s, bool *out)
{
    if (!s || !out)
        return -1;
    while (isspace((unsigned char)*s))
        s++;
    size_t n = strlen(s);
    while (n > 0 && isspace((unsigned char)s[n - 1]))
        n--;
    if (n == 2 && strncmp(s, "on", 2) == 0)
        *out = true;
    else if (n == 3 && strncmp(s, "off", 3) == 0)
        *out = false;
    else
        return -1;
    return 0;
}

enum fusion_light fusion_light_class(fixed4_t level, fixed4_t optimal,
                                     const struct daylight_config *day, int minutes)
{
    if (day && day->enabled && !is_daytime(minutes, day->sunrise_min, day->sunset_min))
        return FUSION_LIGHT_NIGHT;
    return daylight_is_bright(level, optimal) ? FUSION_LIGHT_BRIGHT : FUSION_LIGHT_DIM;
}

int fusion_soil_class(const char *verdict, enum fusion_soil *out)
{
    if (!verdict || !out)
        return -1;
    if (strcmp(verdict, "NEEDS WATER") == 0)
        *out = FUSION_SOIL_NEEDS_WATER;
    else if (strcmp(verdict, "TOO WET") == 0)
        *out = FUSION_SOIL_TOO_WET;
    else if (strcmp(verdict, "SOIL OK") == 0)
        *out = FUSION_SOIL_OK;
    else
        return -1;
    return 0;
}

void fusion_state_init(struct fusion_state *st)
{
    st->stress_ticks = 0;
    st->rot_ticks = 0;
    st->have_status = false;
    st->status = PLANT_OK;
}

/* Count up to `cap` and stop there, so a long run can never overflow. */
static int bump(int n, int cap)
{
    return n < cap ? n + 1 : cap;
}

static enum plant_status decide(struct fusion_state *st, const struct fusion_input *in)
{
    /* 1. A failed sensor: we cannot fuse what we did not see. */
    if (!in->light_ok || !in->soil_ok) {
        st->stress_ticks = 0;
        st->rot_ticks = 0;
        if (!in->light_ok && !in->soil_ok)
            return PLANT_UNKNOWN_BOTH;
        return in->light_ok ? PLANT_UNKNOWN_SOIL : PLANT_UNKNOWN_LIGHT;
    }

    switch (in->soil) {
    case FUSION_SOIL_NEEDS_WATER:
        st->rot_ticks = 0;
        /*
         * Dry + bright: the plant is transpiring hard with no reserve to
         * draw on, so it wilts fast. Dry at night (or in dim light) is just
         * thirsty: water it soon, but nothing is burning.
         */
        if (in->light == FUSION_LIGHT_BRIGHT) {
            st->stress_ticks = bump(st->stress_ticks, STRESS_CONFIRM_TICKS);
            return st->stress_ticks >= STRESS_CONFIRM_TICKS ? PLANT_STRESSED
                                                            : PLANT_NEEDS_WATER;
        }
        st->stress_ticks = 0;
        return PLANT_NEEDS_WATER;

    case FUSION_SOIL_TOO_WET:
        st->stress_ticks = 0;
        /*
         * Wet + starved of light: little light means little transpiration,
         * so the pot will not dry out and the roots sit in water. This is a
         * heuristic warning, not a diagnosis of root rot.
         */
        if (in->light_needs_more) {
            st->rot_ticks = bump(st->rot_ticks, ROT_CONFIRM_TICKS);
            return st->rot_ticks >= ROT_CONFIRM_TICKS ? PLANT_ROT_RISK : PLANT_TOO_WET;
        }
        st->rot_ticks = 0;
        return PLANT_TOO_WET;

    case FUSION_SOIL_OK:
        break;
    }
    st->stress_ticks = 0;
    st->rot_ticks = 0;
    return PLANT_OK;
}

enum plant_status fusion_step(struct fusion_state *st, const struct fusion_input *in,
                              bool *changed, enum plant_status *was)
{
    enum plant_status s = decide(st, in);
    *changed = st->have_status && s != st->status;
    *was = st->status;
    st->status = s;
    st->have_status = true;
    return s;
}

const char *plant_status_str(enum plant_status s)
{
    switch (s) {
    case PLANT_OK:            return "OK";
    case PLANT_NEEDS_WATER:   return "NEEDS WATER";
    case PLANT_STRESSED:      return "STRESSED";
    case PLANT_TOO_WET:       return "TOO WET";
    case PLANT_ROT_RISK:      return "ROT RISK";
    case PLANT_UNKNOWN_LIGHT: return "UNKNOWN(light)";
    case PLANT_UNKNOWN_SOIL:  return "UNKNOWN(soil)";
    case PLANT_UNKNOWN_BOTH:  return "UNKNOWN(both)";
    }
    return "UNKNOWN(both)";
}
