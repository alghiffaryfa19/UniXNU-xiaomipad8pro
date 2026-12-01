// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host test of k27 0082's piano_sleep_next_policy.h: machdep.piano_sleep_max_next's arm (bounds, a boot without piano-sleep),
// its one-shot take at the next suspend (whatever the outcome), its clear, its drop after the TTL, and the suspend's limit:
// the boot argument's piano-sleep-max exactly as before when nothing is armed.
// tooling/k27/test-piano-pm.sh builds and runs it and checks that the 0082 patch carries this header byte for byte.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "piano_sleep_next_policy.h"

static int failures, checks;

#define CHECK(cond, ...) do { checks++; if (!(cond)) { failures++; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); \
	printf("\n"); } } while (0)

#define TTL 600000u   /* the caller's units: ms here */

static struct piano_sleep_next
fresh(void)
{
	struct piano_sleep_next n;
	memset(&n, 0, sizeof(n));
	return n;
}

/* Unset: every suspend's limit is the boot argument's, and nothing is taken (default behaviour unchanged). */
static void
test_unset(void)
{
	static const uint32_t boot[] = { 0, 30, 90, 600, 3600 };
	for (unsigned i = 0; i < sizeof(boot) / sizeof(boot[0]); i++) {
		struct piano_sleep_next n = fresh();
		for (uint64_t t = 0; t < 5 * TTL; t += TTL / 2) {
			const uint32_t taken = piano_sleep_next_take(&n, t, TTL);
			CHECK(taken == 0, "unset: took %u", taken);
			CHECK(piano_sleep_limit_s(boot[i], taken) == boot[i], "unset: limit %u for boot max %u",
			    piano_sleep_limit_s(boot[i], taken), boot[i]);
		}
		CHECK(piano_sleep_next_peek(&n, 0, TTL) == 0, "unset: peek not 0");
		CHECK(n.arms == 0 && n.taken == 0 && n.cleared == 0 && n.dropped == 0 && n.refused == 0, "unset: counters moved");
	}
}

/* Arm, then the next suspend takes it once; the one after has the boot argument's limit again. */
static void
test_arm_take(void)
{
	struct piano_sleep_next n = fresh();
	CHECK(piano_sleep_next_set(&n, true, 90, 1000, TTL) == PIANO_NEXT_ARMED, "arm 90 refused");
	CHECK(n.was_s == 0, "arm: was %u", n.was_s);
	CHECK(piano_sleep_next_peek(&n, 2000, TTL) == 90, "peek after arm: %u", n.armed_s);
	CHECK(piano_sleep_next_peek(&n, 3000, TTL) == 90, "peek is not a take");
	const uint32_t t1 = piano_sleep_next_take(&n, 5000, TTL);
	CHECK(t1 == 90, "first suspend took %u", t1);
	CHECK(piano_sleep_limit_s(0, t1) == 90, "limit with boot max 0: %u", piano_sleep_limit_s(0, t1));
	CHECK(piano_sleep_limit_s(30, t1) == 90, "the one-shot replaces the boot max (30): %u", piano_sleep_limit_s(30, t1));
	CHECK(piano_sleep_limit_s(300, t1) == 90, "the one-shot replaces the boot max (300): %u", piano_sleep_limit_s(300, t1));
	CHECK(piano_sleep_next_peek(&n, 6000, TTL) == 0, "cleared after the take");
	const uint32_t t2 = piano_sleep_next_take(&n, 7000, TTL);
	CHECK(t2 == 0, "second suspend took %u", t2);
	CHECK(piano_sleep_limit_s(0, t2) == 0 && piano_sleep_limit_s(30, t2) == 30, "second suspend: boot max again");
	CHECK(n.arms == 1 && n.taken == 1, "counters: arms %llu taken %llu", (unsigned long long)n.arms, (unsigned long long)n.taken);
}

/* The bounds: 0 clears, 10..600 arm, anything else is refused and changes nothing. */
static void
test_bounds(void)
{
	static const int64_t ok[] = { 10, 11, 90, 300, 599, 600 };
	static const int64_t bad[] = { -1, -600, 1, 9, 601, 1000, 86400, 4294967296LL, -4294967296LL, INT64_MAX, INT64_MIN };
	for (unsigned i = 0; i < sizeof(ok) / sizeof(ok[0]); i++) {
		struct piano_sleep_next n = fresh();
		CHECK(piano_sleep_next_set(&n, true, ok[i], 0, TTL) == PIANO_NEXT_ARMED, "%lld refused", (long long)ok[i]);
		CHECK(n.armed_s == (uint32_t)ok[i], "%lld armed as %u", (long long)ok[i], n.armed_s);
	}
	for (unsigned i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
		struct piano_sleep_next n = fresh();
		CHECK(piano_sleep_next_set(&n, true, bad[i], 0, TTL) == PIANO_NEXT_RANGE, "%lld not refused", (long long)bad[i]);
		CHECK(n.armed_s == 0 && n.arms == 0 && n.refused == 1, "%lld changed the state", (long long)bad[i]);
		/* refused over an arm: the arm stays as it was, its TTL too */
		CHECK(piano_sleep_next_set(&n, true, 45, 100, TTL) == PIANO_NEXT_ARMED, "arm 45");
		CHECK(piano_sleep_next_set(&n, true, bad[i], 200, TTL) == PIANO_NEXT_RANGE, "%lld over an arm", (long long)bad[i]);
		CHECK(n.armed_s == 45 && n.armed_at == 100 && n.was_s == 45, "%lld over an arm changed it (%u at %llu)", (long long)bad[i],
		    n.armed_s, (unsigned long long)n.armed_at);
	}
}

/* 0 clears an arm (and is harmless without one); a new value replaces the old and restarts the TTL. */
static void
test_clear_rearm(void)
{
	struct piano_sleep_next n = fresh();
	CHECK(piano_sleep_next_set(&n, true, 0, 0, TTL) == PIANO_NEXT_CLEARED, "clear without an arm");
	CHECK(n.cleared == 0 && n.was_s == 0, "clear without an arm counted");
	CHECK(piano_sleep_next_set(&n, true, 120, 10, TTL) == PIANO_NEXT_ARMED, "arm 120");
	CHECK(piano_sleep_next_set(&n, true, 0, 20, TTL) == PIANO_NEXT_CLEARED, "clear 120");
	CHECK(n.was_s == 120 && n.cleared == 1 && n.armed_s == 0, "clear: was %u cleared %llu", n.was_s,
	    (unsigned long long)n.cleared);
	CHECK(piano_sleep_next_take(&n, 30, TTL) == 0, "the suspend after a clear took something");
	CHECK(piano_sleep_next_set(&n, true, 60, 100, TTL) == PIANO_NEXT_ARMED, "arm 60");
	CHECK(piano_sleep_next_set(&n, true, 200, TTL - 1, TTL) == PIANO_NEXT_ARMED, "re-arm 200");
	CHECK(n.was_s == 60 && n.armed_s == 200 && n.armed_at == TTL - 1, "re-arm: was %u now %u", n.was_s, n.armed_s);
	CHECK(piano_sleep_next_peek(&n, TTL + 50, TTL) == 200, "re-arm restarts the TTL");
	CHECK(piano_sleep_next_take(&n, TTL + 60, TTL) == 200, "re-armed value taken");
	CHECK(n.arms == 3 && n.taken == 1 && n.dropped == 0 && n.cleared == 1, "counters after re-arm");
}

/* An arm no suspend takes within the TTL is dropped: at the read, at a write, or at the suspend's entry. */
static void
test_ttl(void)
{
	struct piano_sleep_next n = fresh();
	CHECK(piano_sleep_next_set(&n, true, 90, 1000, TTL) == PIANO_NEXT_ARMED, "arm");
	CHECK(piano_sleep_next_take(&n, 1000 + TTL - 1, TTL) == 90, "taken just inside the TTL");

	n = fresh();
	(void)piano_sleep_next_set(&n, true, 90, 1000, TTL);
	CHECK(piano_sleep_next_take(&n, 1000 + TTL, TTL) == 0, "taken at the TTL");
	CHECK(n.dropped == 1 && n.was_s == 90 && n.taken == 0, "drop at the take not counted");

	n = fresh();
	(void)piano_sleep_next_set(&n, true, 90, 1000, TTL);
	CHECK(piano_sleep_next_peek(&n, 1000 + 2 * TTL, TTL) == 0, "peek after the TTL");
	CHECK(n.dropped == 1, "drop at the peek not counted");
	CHECK(piano_sleep_next_take(&n, 1000 + 3 * TTL, TTL) == 0 && n.dropped == 1, "dropped twice");

	n = fresh();
	(void)piano_sleep_next_set(&n, true, 90, 1000, TTL);
	CHECK(piano_sleep_next_expire(&n, 1000 + TTL, TTL), "expire said nothing");
	CHECK(!piano_sleep_next_expire(&n, 1000 + TTL, TTL), "expire twice");
	(void)piano_sleep_next_set(&n, true, 90, 5000, TTL);
	CHECK(piano_sleep_next_set(&n, true, 0, 5000 + TTL, TTL) == PIANO_NEXT_CLEARED, "clear after the TTL");
	CHECK(n.was_s == 0 && n.cleared == 0 && n.dropped == 2, "a clear after the TTL counts a drop, not a clear");
}

/* A boot without piano-sleep=1: every write refused, nothing armed, the read 0. */
static void
test_off(void)
{
	struct piano_sleep_next n = fresh();
	static const int64_t v[] = { 0, 10, 90, 600, 601, -1 };
	for (unsigned i = 0; i < sizeof(v) / sizeof(v[0]); i++) {
		CHECK(piano_sleep_next_set(&n, false, v[i], 0, TTL) == PIANO_NEXT_OFF, "off: %lld not refused", (long long)v[i]);
	}
	CHECK(n.armed_s == 0 && n.arms == 0 && n.refused == 6, "off: state changed");
	CHECK(piano_sleep_next_peek(&n, 0, TTL) == 0 && piano_sleep_next_take(&n, 0, TTL) == 0, "off: something armed");
}

/* A test's cycles: arm before each sleep; each suspend takes its own; a cancelled or aborted one uses its arm up too. */
static void
test_cycles(void)
{
	struct piano_sleep_next n = fresh();
	uint64_t t = 0;
	for (int cycle = 0; cycle < 3; cycle++) {
		CHECK(piano_sleep_next_set(&n, true, 90, t, TTL) == PIANO_NEXT_ARMED, "cycle %d arm", cycle);
		t += 4000;                                         /* pmset sleepnow, the drivers go down */
		const uint32_t s = piano_sleep_next_take(&n, t, TTL);
		CHECK(piano_sleep_limit_s(0, s) == 90, "cycle %d limit %u", cycle, piano_sleep_limit_s(0, s));
		t += 90000 + 60000;                                /* the timer, the wake, the reads */
	}
	/* cancelled (or aborted) suspend: the entry took the arm; the owner's next sleep has none */
	(void)piano_sleep_next_set(&n, true, 90, t, TTL);
	CHECK(piano_sleep_next_take(&n, t + 1000, TTL) == 90, "the cancelled suspend's take");
	CHECK(piano_sleep_limit_s(0, piano_sleep_next_take(&n, t + 2000, TTL)) == 0, "the owner's next sleep got a timer");
	CHECK(n.arms == 4 && n.taken == 4 && n.dropped == 0, "cycle counters");
}

int
main(void)
{
	test_unset();
	test_arm_take();
	test_bounds();
	test_clear_rearm();
	test_ttl();
	test_off();
	test_cycles();
	printf("test_piano_sleep_next_policy: %d checks, %d failures\n", checks, failures);
	return failures == 0 ? 0 : 1;
}
