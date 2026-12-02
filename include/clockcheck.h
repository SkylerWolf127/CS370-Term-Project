#ifndef PLANTSENSE_CLOCKCHECK_H
#define PLANTSENSE_CLOCKCHECK_H

/*
 * Clock sanity. The Pi has no battery-backed clock: after a power cut it
 * boots with a stale time until NTP fixes it, and then the clock jumps.
 * Time and sleep come in as function pointers so tests use a fake clock.
 */

#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <time.h>

/* At start, wait at most this long for the clock to pass last_tick. */
#define CLOCK_WAIT_MAX_S 120
/* A tick gap > 2 * interval + this (or < 0) counts as a clock step. */
#define CLOCK_JUMP_SLACK_S 5

typedef time_t (*clock_now_fn)(void);
typedef void (*clock_sleep_fn)(int seconds);  /* may return early on a signal */

enum clock_wait_result { CLOCK_OK, CLOCK_BEHIND, CLOCK_STOPPED };

/*
 * If now < last_tick, sleep 1 s at a time, up to max_s, until it isn't.
 * Returns CLOCK_STOPPED if *stop becomes nonzero. On CLOCK_BEHIND,
 * *behind_s gets last_tick - now.
 */
enum clock_wait_result clock_wait_sane(int64_t last_tick, int max_s, clock_now_fn now,
                                       clock_sleep_fn sleep_fn,
                                       const volatile sig_atomic_t *stop, int64_t *behind_s);

/* True if prev -> now is negative or longer than 2 * interval + slack. */
bool clock_stepped(int64_t prev, int64_t now, int interval_s);

#endif
