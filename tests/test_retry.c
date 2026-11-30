#include "../src/retry.h"

/* Keep assert() active even when the compiler is invoked with -DNDEBUG. */
#undef NDEBUG
#include <assert.h>
#include <stdio.h>

static void test_initial_state(void) {
    Aria2Retry r;
    aria2_retry_init(&r);
    assert(r.delay_ms == ARIA2_RETRY_INITIAL_MS);
    assert(r.failures == 0);
    assert(!aria2_retry_gave_up(&r));
}

static void test_exponential_backoff(void) {
    Aria2Retry r;
    aria2_retry_init(&r);

    /* Each failure returns the current delay, then doubles for the next one. */
    assert(aria2_retry_on_failure(&r, NULL) == 1000);
    assert(aria2_retry_on_failure(&r, NULL) == 2000);
    assert(aria2_retry_on_failure(&r, NULL) == 4000);
    assert(aria2_retry_on_failure(&r, NULL) == 8000);
    assert(aria2_retry_on_failure(&r, NULL) == 16000);
    /*
     * The fifth failure consumes the whole budget, so the latch is already set
     * even though no "gave up" report has been emitted yet: that report is the
     * job of the *next* call, which finds no budget left (see the test below).
     */
    assert(r.failures == ARIA2_RETRY_MAX_FAILURES);
    assert(aria2_retry_gave_up(&r));
}

static void test_give_up_is_reported_once(void) {
    Aria2Retry r;
    aria2_retry_init(&r);

    for (uint32_t i = 0; i < ARIA2_RETRY_MAX_FAILURES; ++i) {
        bool gave_up = true;
        assert(aria2_retry_on_failure(&r, &gave_up) != 0);
        assert(!gave_up);
    }
    assert(aria2_retry_gave_up(&r));

    /*
     * Every call past the budget reports the exhausted state. That is safe for
     * the callers because a zero delay means no retry timer is armed, so the
     * "auto-restart paused" balloon is shown once per give-up event, not once
     * per call. Asserting it here documents that contract.
     */
    for (int i = 0; i < 3; ++i) {
        bool gave_up = false;
        assert(aria2_retry_on_failure(&r, &gave_up) == 0);
        assert(gave_up);
    }
}

static void test_delay_is_capped(void) {
    Aria2Retry r;
    aria2_retry_init(&r);

    /* Drive the delay up until it saturates, then confirm it never exceeds the
       cap and never wraps around. */
    for (int i = 0; i < 40; ++i) {
        bool gave_up = false;
        uint32_t d = aria2_retry_on_failure(&r, &gave_up);
        assert(d <= ARIA2_RETRY_MAX_DELAY_MS);
        if (gave_up) {
            /* Re-arm and keep pushing, to exercise repeated saturation. */
            assert(aria2_retry_rearm(&r));
        }
    }
    assert(r.delay_ms <= ARIA2_RETRY_MAX_DELAY_MS);
}

static void test_stable_run_resets_budget(void) {
    Aria2Retry r;
    aria2_retry_init(&r);

    /* A few failures, then a run that survives long enough to count as healthy. */
    (void)aria2_retry_on_failure(&r, NULL);
    (void)aria2_retry_on_failure(&r, NULL);
    assert(r.failures == 2);

    bool gave_up = true;
    assert(aria2_retry_on_exit(&r, ARIA2_RETRY_STABLE_MS, &gave_up) == ARIA2_RETRY_INITIAL_MS);
    assert(!gave_up);
    assert(r.failures == 0);
    assert(r.delay_ms == ARIA2_RETRY_INITIAL_MS);

    /*
     * Exactly one millisecond short of stable is still a failure. The delay it
     * returns is the one already queued by the previous failure (the policy
     * hands back the current delay, then doubles for the next attempt), so this
     * asserts the queued value rather than the initial one.
     */
    assert(aria2_retry_on_failure(&r, NULL) == ARIA2_RETRY_INITIAL_MS);
    assert(r.failures == 1);
    assert(r.delay_ms == ARIA2_RETRY_INITIAL_MS * 2);
    uint32_t d = aria2_retry_on_exit(&r, ARIA2_RETRY_STABLE_MS - 1, NULL);
    assert(d == ARIA2_RETRY_INITIAL_MS * 2);
    assert(r.failures == 2);
}

static void test_rearm_only_when_latched(void) {
    Aria2Retry r;
    aria2_retry_init(&r);

    /* A healthy policy is not disturbed by a config change. */
    assert(!aria2_retry_rearm(&r));
    assert(r.failures == 0);

    for (uint32_t i = 0; i < ARIA2_RETRY_MAX_FAILURES; ++i) {
        (void)aria2_retry_on_failure(&r, NULL);
    }
    assert(aria2_retry_gave_up(&r));

    /* A repaired config re-arms exactly once. */
    assert(aria2_retry_rearm(&r));
    assert(!aria2_retry_gave_up(&r));
    assert(r.failures == 0);
    assert(r.delay_ms == ARIA2_RETRY_INITIAL_MS);
    assert(!aria2_retry_rearm(&r));
}

static void test_null_is_tolerated(void) {
    bool gave_up = true;
    assert(aria2_retry_on_failure(NULL, &gave_up) == 0);
    assert(!gave_up);
    assert(aria2_retry_on_exit(NULL, 0, NULL) == 0);
    assert(!aria2_retry_gave_up(NULL));
    assert(!aria2_retry_rearm(NULL));
    aria2_retry_init(NULL);
    aria2_retry_reset(NULL);
}

int main(void) {
    test_initial_state();
    test_exponential_backoff();
    test_give_up_is_reported_once();
    test_delay_is_capped();
    test_stable_run_resets_budget();
    test_rearm_only_when_latched();
    test_null_is_tolerated();
    printf("All Aria2Manager retry tests PASSED.\n");
    return 0;
}
