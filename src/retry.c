#include "retry.h"

void aria2_retry_init(Aria2Retry *r) {
    if (!r) return;
    r->delay_ms = ARIA2_RETRY_INITIAL_MS;
    r->failures = 0;
}

void aria2_retry_reset(Aria2Retry *r) {
    aria2_retry_init(r);
}

uint32_t aria2_retry_on_failure(Aria2Retry *r, bool *out_gave_up) {
    if (out_gave_up) *out_gave_up = false;
    if (!r) return 0;

    if (r->failures >= ARIA2_RETRY_MAX_FAILURES) {
        if (out_gave_up) *out_gave_up = true;
        return 0;
    }

    r->failures++;

    uint32_t delay = r->delay_ms;
    uint32_t next = r->delay_ms * 2U;
    /* Guard the doubling against overflow before clamping. */
    r->delay_ms = (next < r->delay_ms || next > ARIA2_RETRY_MAX_DELAY_MS)
                      ? ARIA2_RETRY_MAX_DELAY_MS
                      : next;
    return delay;
}

uint32_t aria2_retry_on_exit(Aria2Retry *r, uint64_t uptime_ms, bool *out_gave_up) {
    if (out_gave_up) *out_gave_up = false;
    if (!r) return 0;

    if (uptime_ms >= ARIA2_RETRY_STABLE_MS) {
        aria2_retry_reset(r);
        return ARIA2_RETRY_INITIAL_MS;
    }
    return aria2_retry_on_failure(r, out_gave_up);
}

bool aria2_retry_gave_up(const Aria2Retry *r) {
    return r && r->failures >= ARIA2_RETRY_MAX_FAILURES;
}

bool aria2_retry_rearm(Aria2Retry *r) {
    if (!aria2_retry_gave_up(r)) return false;
    aria2_retry_reset(r);
    return true;
}
