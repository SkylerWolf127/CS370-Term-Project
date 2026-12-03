#include "clockcheck.h"

enum clock_wait_result clock_wait_sane(int64_t last_tick, int max_s, clock_now_fn now,
                                       clock_sleep_fn sleep_fn,
                                       const volatile sig_atomic_t *stop, int64_t *behind_s)
{
    for (int waited = 0;; waited++) {
        int64_t t = (int64_t)now();
        if (t >= last_tick)
            return CLOCK_OK;
        if (stop && *stop)
            return CLOCK_STOPPED;
        if (waited >= max_s) {
            if (behind_s)
                *behind_s = last_tick - t;
            return CLOCK_BEHIND;
        }
        sleep_fn(1);
    }
}

bool clock_stepped(int64_t prev, int64_t now, int interval_s)
{
    int64_t gap = now - prev;
    return gap < 0 || gap > 2 * (int64_t)interval_s + CLOCK_JUMP_SLACK_S;
}
