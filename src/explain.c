#include "explain.h"

#include <stdio.h>

void explain_state_init(struct explain_state *ex)
{
    *ex = (struct explain_state){ .open = false };
}

/* Window an interval ending at `t` belongs to: (k*3600, (k+1)*3600]. */
static int64_t window_of(int64_t t)
{
    int64_t w = EXPLAIN_WINDOW_S;
    int64_t q = (t - 1) / w;
    return (t - 1) % w < 0 ? q - 1 : q;  /* floor, for any sign */
}

static void close_window(struct explain_state *ex, struct explain_result *out)
{
    ex->open = false;
    /* Watering and drainage are fast on purpose. */
    if (ex->tainted) {
        out->outcome = EXPLAIN_WATERING;
        return;
    }
    /* Too little of the hour seen to say anything about it. */
    if (ex->valid_s * 100 < (int64_t)EXPLAIN_COVER_PCT * EXPLAIN_WINDOW_S) {
        out->outcome = EXPLAIN_LOW_COVERAGE;
        return;
    }
    out->light = ex->bright_s * 100 >= (int64_t)EXPLAIN_BRIGHT_PCT * ex->valid_s
                     ? DRY_BRIGHT : DRY_OTHER;
    if (!dry_rate(&ex->base[out->light], &out->expected)) {
        out->outcome = EXPLAIN_NO_BASELINE;
        return;
    }
    /* The window's own rate, rounded half up once, clamped at >= 0. Not
     * dry_rate: its MIN_OBS_S would refuse every window under 100 %. */
    int64_t num;
    out->rate = 0;
    if (ex->drop > 0) {
        if (__builtin_mul_overflow(ex->drop, (int64_t)3600, &num)
            || __builtin_add_overflow(num, ex->valid_s / 2, &num)) {
            out->outcome = EXPLAIN_NO_BASELINE;
            return;
        }
        out->rate = num / ex->valid_s;
    }
    int64_t limit;
    bool fast = !__builtin_mul_overflow(out->expected, (int64_t)FAST_FACTOR, &limit)
                && out->rate >= limit && out->rate >= FAST_MIN_RATE;
    out->outcome = fast ? EXPLAIN_FAST : EXPLAIN_NORMAL;
}

void explain_step(struct explain_state *ex, const struct dry_state *before,
                  const struct dry_input *in, struct explain_result *out)
{
    *out = (struct explain_result){ .outcome = EXPLAIN_NONE, .light = DRY_OTHER };
    int64_t win = window_of(in->now);

    /* Ticks stopped or skipped past the end of the open window: close it. */
    if (ex->open && win != ex->win)
        close_window(ex, out);
    if (!ex->open) {
        /* The long-run rates as they were before any of this window. */
        *ex = (struct explain_state){ .open = true, .win = win };
        ex->base[DRY_BRIGHT] = before->bucket[DRY_BRIGHT];
        ex->base[DRY_OTHER] = before->bucket[DRY_OTHER];
    }

    /* Same rules as the drying model, by construction. */
    struct dry_interval iv;
    dry_interval(before, in, &iv);
    if (iv.kind == DRY_IV_WATERING || iv.kind == DRY_IV_SETTLE
        || (in->soil_ok && in->now < before->settle_until))
        ex->tainted = true;
    if (iv.kind == DRY_IV_LEARN
        && !__builtin_add_overflow(ex->drop, iv.drop, &ex->drop)) {
        ex->valid_s += iv.dt;
        if (iv.cls == DRY_BRIGHT)
            ex->bright_s += iv.dt;
    }

    /* This interval ends exactly on the hour: the window is complete. An
     * earlier close this tick (a missed boundary) has already reported. */
    if (in->now % EXPLAIN_WINDOW_S == 0 && out->outcome == EXPLAIN_NONE)
        close_window(ex, out);
}

char *explain_event_text(const struct explain_result *r, char *buf, size_t len)
{
    char a[FIXED4_STR_LEN], b[FIXED4_STR_LEN];
    snprintf(buf, len, "EVENT drying=FAST rate=%s%%/h expected=%s%%/h light=%s"
                       " maybe=drainage,heat,loose-sensor",
             fixed4_format(r->rate, a, sizeof a), fixed4_format(r->expected, b, sizeof b),
             r->light == DRY_BRIGHT ? "BRIGHT" : "OTHER");
    return buf;
}
