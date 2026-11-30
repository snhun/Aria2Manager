#ifndef ARIA2_RETRY_H
#define ARIA2_RETRY_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Restart policy for the aria2 child process, factored out of aria2_proc.c so
 * it can be exercised without Win32.
 *
 * The policy has three parts:
 *   - a start that survives ARIA2_RETRY_STABLE_MS is considered healthy and
 *     resets the budget;
 *   - otherwise each consecutive failure doubles the delay, capped at
 *     ARIA2_RETRY_MAX_DELAY_MS;
 *   - after ARIA2_RETRY_MAX_FAILURES consecutive failures the policy gives up
 *     and stops scheduling restarts until something re-arms it.
 */

#define ARIA2_RETRY_STABLE_MS       (60U * 1000U)
#define ARIA2_RETRY_INITIAL_MS      1000U
#define ARIA2_RETRY_MAX_DELAY_MS    30000U
#define ARIA2_RETRY_MAX_FAILURES    5U

typedef struct Aria2Retry {
    uint32_t delay_ms;      /* delay to use for the next attempt */
    uint32_t failures;      /* consecutive failures since the last healthy run */
} Aria2Retry;

void aria2_retry_init(Aria2Retry *r);

/* Forget the failure history: the next attempt starts from the initial delay. */
void aria2_retry_reset(Aria2Retry *r);

/*
 * Record one failed attempt (process exited too early, or CreateProcess failed).
 * Returns the delay before the next attempt, or 0 when the budget is exhausted.
 * *out_gave_up is set when this call is the one that exhausts it, so callers can
 * report the condition exactly once.
 */
uint32_t aria2_retry_on_failure(Aria2Retry *r, bool *out_gave_up);

/*
 * Record that the process ran for `uptime_ms`. A run at or beyond
 * ARIA2_RETRY_STABLE_MS clears the history and asks for an immediate restart;
 * a shorter run counts as a failure and returns the backoff delay.
 */
uint32_t aria2_retry_on_exit(Aria2Retry *r, uint64_t uptime_ms, bool *out_gave_up);

/* True once the budget is exhausted and restarts are suspended. */
bool aria2_retry_gave_up(const Aria2Retry *r);

/*
 * Clear the give-up latch so a repaired configuration can be retried. Returns
 * true only when the latch was actually set, so callers do not restart a
 * healthy process just because a file changed.
 */
bool aria2_retry_rearm(Aria2Retry *r);

#ifdef __cplusplus
}
#endif

#endif /* ARIA2_RETRY_H */
