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
    assert(!aria2_retry_has_failures(&r));
}

static void test_exponential_backoff(void) {
    Aria2Retry r;
    aria2_retry_init(&r);
    bool gave_up = true;

    assert(aria2_retry_on_failure(&r, &gave_up) == 1000 && !gave_up);
    assert(aria2_retry_has_failures(&r));
    assert(!aria2_retry_gave_up(&r));
    assert(aria2_retry_on_failure(&r, &gave_up) == 2000 && !gave_up);
    assert(aria2_retry_on_failure(&r, &gave_up) == 4000 && !gave_up);
    assert(aria2_retry_on_failure(&r, &gave_up) == 8000 && !gave_up);
    assert(!aria2_retry_gave_up(&r));

    /* 5th consecutive failure immediately trips the circuit breaker (returns 0). */
    assert(aria2_retry_on_failure(&r, &gave_up) == 0 && gave_up);
    assert(r.failures == ARIA2_RETRY_MAX_FAILURES);
    assert(aria2_retry_gave_up(&r));
}

static void test_give_up_is_reported_once(void) {
    Aria2Retry r;
    aria2_retry_init(&r);

    for (uint32_t i = 0; i + 1 < ARIA2_RETRY_MAX_FAILURES; ++i) {
        bool gave_up = true;
        assert(aria2_retry_on_failure(&r, &gave_up) != 0);
        assert(!gave_up);
        assert(!aria2_retry_gave_up(&r));
    }

    /* Final failure trips immediately and stays latched on subsequent calls. */
    for (int i = 0; i < 3; ++i) {
        bool gave_up = false;
        assert(aria2_retry_on_failure(&r, &gave_up) == 0);
        assert(gave_up);
        assert(aria2_retry_gave_up(&r));
    }
}

static void test_delay_is_capped(void) {
    Aria2Retry r;
    aria2_retry_init(&r);

    for (int i = 0; i < 40; ++i) {
        bool gave_up = false;
        uint32_t d = aria2_retry_on_failure(&r, &gave_up);
        assert(d <= ARIA2_RETRY_MAX_DELAY_MS);
        if (gave_up) {
            aria2_retry_reset(&r);
        }
    }
    assert(r.delay_ms <= ARIA2_RETRY_MAX_DELAY_MS);

    /* Directly exercise the max-delay cap branch (delay_ms > MAX_DELAY_MS / 2). */
    aria2_retry_init(&r);
    r.delay_ms = (ARIA2_RETRY_MAX_DELAY_MS / 2U) + 1000U;
    bool gave_up = true;
    uint32_t d = aria2_retry_on_failure(&r, &gave_up);
    assert(!gave_up);
    assert(d == (ARIA2_RETRY_MAX_DELAY_MS / 2U) + 1000U);
    assert(r.delay_ms == ARIA2_RETRY_MAX_DELAY_MS);
}

static void test_stable_run_resets_budget(void) {
    Aria2Retry r;
    aria2_retry_init(&r);

    (void)aria2_retry_on_failure(&r, NULL);
    (void)aria2_retry_on_failure(&r, NULL);
    assert(r.failures == 2);

    bool gave_up = true;
    assert(aria2_retry_on_exit(&r, ARIA2_RETRY_STABLE_MS, &gave_up) == ARIA2_RETRY_INITIAL_MS);
    assert(!gave_up);
    assert(r.failures == 0);
    assert(!aria2_retry_has_failures(&r));
    assert(r.delay_ms == ARIA2_RETRY_INITIAL_MS);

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

    assert(r.failures == 0);

    for (uint32_t i = 0; i < ARIA2_RETRY_MAX_FAILURES; ++i) {
        (void)aria2_retry_on_failure(&r, NULL);
    }
    assert(aria2_retry_gave_up(&r));

    aria2_retry_reset(&r);
    assert(!aria2_retry_gave_up(&r));
    assert(!aria2_retry_has_failures(&r));
    assert(r.failures == 0);
    assert(r.delay_ms == ARIA2_RETRY_INITIAL_MS);
}

static void test_null_is_tolerated(void) {
    bool gave_up = true;
    assert(aria2_retry_on_failure(NULL, &gave_up) == 0);
    assert(!gave_up);
    assert(aria2_retry_on_exit(NULL, 0, NULL) == 0);
    assert(!aria2_retry_gave_up(NULL));
    assert(!aria2_retry_has_failures(NULL));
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
