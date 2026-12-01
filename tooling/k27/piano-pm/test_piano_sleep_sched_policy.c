// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host test of k27 0088's piano_sleep_sched_policy.h: piano-sleep-sched=1's table of scheduled wakes (the PM settings PianoPolicy
// relays, PianoPower's battery check), the earliest as a suspend's timer with no 600 s cap, the kind that names the WakeType, the
// calendar kinds used up when they fire and dropped when stale, the relative wake used up by the next suspend whatever its
// outcome, the battery check kept, and 0062 / 0082's timer exactly as before when nothing is armed or when it comes first.
// tooling/k27/test-piano-pm.sh builds and runs it and checks that the 0088 patch carries this header byte for byte.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "piano_sleep_sched_policy.h"

static int failures, checks;

#define CHECK(cond, ...) do { checks++; if (!(cond)) { failures++; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); \
	printf("\n"); } } while (0)

#define NOW 1795000000ull   /* 2026-11-18: a calendar that is up */

static struct piano_sched
fresh(void)
{
	struct piano_sched s;
	memset(&s, 0, sizeof(s));
	return s;
}

/* One suspend, as piano_s2idle_enter runs it: pick at the entry, the limit against 0062's timer, the wake. WOKE_TIMER: the loop
 * ended by its limit (else a key or the cover first). Returns the limit; *KIND the scheduled kind of the wake (NONE otherwise). */
static uint32_t
suspend(struct piano_sched *s, uint64_t now, uint32_t timer_s, bool woke_timer, uint32_t *kind)
{
	uint32_t k = PIANO_SCHED_NONE;
	const uint32_t in = piano_sched_pick(s, now, &k);
	bool first = false;
	const uint32_t limit = piano_sched_limit(timer_s, in, k, &first);
	*kind = piano_sched_woke(s, woke_timer, first, first ? k : PIANO_SCHED_NONE);
	return limit;
}

/* Off (no piano-sleep-sched): every write refused, nothing armed, the timer exactly as before. */
static void
test_off(void)
{
	struct piano_sched s = fresh();
	for (uint32_t k = 0; k < PIANO_SCHED_KINDS + 2; k++) {
		CHECK(piano_sched_set(&s, false, k, NOW + 100, NOW) == PIANO_SCHED_OFF, "off: kind %u not refused", k);
	}
	for (uint32_t k = 0; k < PIANO_SCHED_KINDS; k++) {
		CHECK(s.at[k] == 0, "off: kind %u armed", k);
	}
	static const uint32_t timers[] = { 0, 30, 600, 3600 };
	for (unsigned i = 0; i < sizeof(timers) / sizeof(timers[0]); i++) {
		uint32_t kind = 99;
		CHECK(suspend(&s, NOW, timers[i], true, &kind) == timers[i], "off: limit changed for timer %u", timers[i]);
		CHECK(kind == PIANO_SCHED_NONE, "off: a scheduled kind %u", kind);
	}
	CHECK(s.sets == 0 && s.last_kind == PIANO_SCHED_NONE, "off: counters moved");
}

/* A query answers without changing anything. */
static void
test_query(void)
{
	struct piano_sched s = fresh();
	CHECK(piano_sched_set(&s, true, PIANO_SCHED_NONE, 0, NOW) == PIANO_SCHED_ARMED, "query on: not ARMED");
	CHECK(piano_sched_set(&s, false, PIANO_SCHED_NONE, 0, NOW) == PIANO_SCHED_OFF, "query off: not OFF");
	CHECK(s.sets == 0, "query: a set counted");
}

/* Schedule -> deadline: a maintenance calendar time becomes the suspend's timer, in seconds from the entry, no 600 s cap. */
static void
test_calendar_deadline(void)
{
	static const uint64_t ins[] = { 1, 60, 601, 3600, 7 * 86400 };
	static const uint32_t kinds[] = { PIANO_SCHED_AUTOWAKE, PIANO_SCHED_MAINTENANCE, PIANO_SCHED_SLEEPSERVICE };
	for (unsigned j = 0; j < 3; j++) {
		for (unsigned i = 0; i < sizeof(ins) / sizeof(ins[0]); i++) {
			struct piano_sched s = fresh();
			CHECK(piano_sched_set(&s, true, kinds[j], NOW + ins[i], NOW) == PIANO_SCHED_ARMED, "%s +%llu not armed",
			    piano_sched_kind_name(kinds[j]), (unsigned long long)ins[i]);
			uint32_t kind = 0;
			const uint32_t limit = suspend(&s, NOW, 0, true, &kind);
			CHECK(limit == ins[i], "%s +%llu: limit %u", piano_sched_kind_name(kinds[j]), (unsigned long long)ins[i], limit);
			CHECK(kind == kinds[j], "%s: woke kind %u", piano_sched_kind_name(kinds[j]), kind);
			CHECK(s.at[kinds[j]] == 0, "%s: not used up when it fired", piano_sched_kind_name(kinds[j]));
			CHECK(s.fired[kinds[j]] == 1 && s.last_kind == kinds[j], "%s: fired/last_kind", piano_sched_kind_name(kinds[j]));
			/* The next suspend: nothing left (a fired alarm never fires twice) */
			CHECK(suspend(&s, NOW + ins[i], 0, true, &kind) == 0 && kind == PIANO_SCHED_NONE, "%s: fired twice",
			    piano_sched_kind_name(kinds[j]));
		}
	}
}

/* The entry later than the arm: the remaining time, not the original. */
static void
test_calendar_elapsed(void)
{
	struct piano_sched s = fresh();
	piano_sched_set(&s, true, PIANO_SCHED_MAINTENANCE, NOW + 3600, NOW);
	uint32_t kind = 0;
	CHECK(suspend(&s, NOW + 1000, 0, true, &kind) == 2600 && kind == PIANO_SCHED_MAINTENANCE, "elapsed: limit not 2600");
}

/* A calendar time already past: at the write nothing is armed (PAST); one that passed while awake is dropped at the entry. */
static void
test_calendar_past_and_stale(void)
{
	struct piano_sched s = fresh();
	CHECK(piano_sched_set(&s, true, PIANO_SCHED_MAINTENANCE, NOW, NOW) == PIANO_SCHED_PAST, "now: not PAST");
	CHECK(piano_sched_set(&s, true, PIANO_SCHED_MAINTENANCE, NOW - 5, NOW) == PIANO_SCHED_PAST, "past: not PAST");
	CHECK(s.at[PIANO_SCHED_MAINTENANCE] == 0 && s.past == 2, "past: armed");
	piano_sched_set(&s, true, PIANO_SCHED_SLEEPSERVICE, NOW + 30, NOW);
	uint32_t kind = 99;
	CHECK(suspend(&s, NOW + 30, 0, true, &kind) == 0 && kind == PIANO_SCHED_NONE, "stale: still used");
	CHECK(s.stale[PIANO_SCHED_SLEEPSERVICE] == 1 && s.at[PIANO_SCHED_SLEEPSERVICE] == 0, "stale: not dropped");
	/* not a date */
	CHECK(piano_sched_set(&s, true, PIANO_SCHED_AUTOWAKE, 12345, NOW) == PIANO_SCHED_BAD, "not a date: accepted");
}

/* No calendar yet at the entry (before the RTC / network time): calendar kinds wait, relative and battery still work. */
static void
test_no_calendar(void)
{
	struct piano_sched s = fresh();
	piano_sched_set(&s, true, PIANO_SCHED_MAINTENANCE, NOW + 100, NOW);
	piano_sched_set(&s, true, PIANO_SCHED_BATTERY, 1800, NOW);
	uint32_t kind = 0;
	CHECK(suspend(&s, 100, 0, true, &kind) == 1800 && kind == PIANO_SCHED_BATTERY, "no calendar: battery not used");
	CHECK(s.at[PIANO_SCHED_MAINTENANCE] == NOW + 100, "no calendar: maintenance lost");
}

/* WakeRelativeToSleep: the next suspend uses it up whatever its outcome (a key first, or a cancel), never a later one. */
static void
test_relative(void)
{
	struct piano_sched s = fresh();
	CHECK(piano_sched_set(&s, true, PIANO_SCHED_RELATIVE, 120, NOW) == PIANO_SCHED_ARMED, "relative not armed");
	uint32_t kind = 0;
	CHECK(suspend(&s, NOW, 0, true, &kind) == 120 && kind == PIANO_SCHED_RELATIVE, "relative: limit/kind");
	CHECK(s.at[PIANO_SCHED_RELATIVE] == 0, "relative: not used up");
	piano_sched_set(&s, true, PIANO_SCHED_RELATIVE, 120, NOW);
	CHECK(suspend(&s, NOW, 0, false, &kind) == 120 && kind == PIANO_SCHED_NONE, "relative, key first: kind %u", kind);
	CHECK(s.last_kind == PIANO_SCHED_NONE, "relative, key first: last_kind");
	CHECK(suspend(&s, NOW, 0, true, &kind) == 0 && kind == PIANO_SCHED_NONE, "relative reached a later suspend");
	CHECK(piano_sched_set(&s, true, PIANO_SCHED_RELATIVE, PIANO_SCHED_RELATIVE_MAX_S + 1ull, NOW) == PIANO_SCHED_BAD,
	    "relative: too long accepted");
}

/* The battery check: bounds, kept across suspends (not used up), cleared by 0. */
static void
test_battery(void)
{
	struct piano_sched s = fresh();
	CHECK(piano_sched_set(&s, true, PIANO_SCHED_BATTERY, 59, NOW) == PIANO_SCHED_BAD, "battery 59 accepted");
	CHECK(piano_sched_set(&s, true, PIANO_SCHED_BATTERY, 86401, NOW) == PIANO_SCHED_BAD, "battery 86401 accepted");
	CHECK(piano_sched_set(&s, true, PIANO_SCHED_BATTERY, 1800, NOW) == PIANO_SCHED_ARMED, "battery 1800 refused");
	for (int i = 0; i < 5; i++) {
		uint32_t kind = 0;
		CHECK(suspend(&s, NOW + (uint64_t)i * 1800, 0, true, &kind) == 1800 && kind == PIANO_SCHED_BATTERY, "battery %d", i);
	}
	CHECK(s.fired[PIANO_SCHED_BATTERY] == 5, "battery fired %llu", (unsigned long long)s.fired[PIANO_SCHED_BATTERY]);
	CHECK(piano_sched_set(&s, true, PIANO_SCHED_BATTERY, 0, NOW) == PIANO_SCHED_CLEARED, "battery clear");
	uint32_t kind = 0;
	CHECK(suspend(&s, NOW, 0, true, &kind) == 0 && kind == PIANO_SCHED_NONE, "battery after clear");
}

/* The earliest wins; ties by the documented order; 0062's timer keeps the wake when it comes first or at the same time. */
static void
test_earliest_and_timer(void)
{
	struct piano_sched s = fresh();
	piano_sched_set(&s, true, PIANO_SCHED_MAINTENANCE, NOW + 900, NOW);
	piano_sched_set(&s, true, PIANO_SCHED_BATTERY, 1800, NOW);
	piano_sched_set(&s, true, PIANO_SCHED_AUTOWAKE, NOW + 4000, NOW);
	uint32_t kind = 0;
	CHECK(suspend(&s, NOW, 0, true, &kind) == 900 && kind == PIANO_SCHED_MAINTENANCE, "earliest: maintenance");
	CHECK(s.at[PIANO_SCHED_AUTOWAKE] == NOW + 4000 && s.at[PIANO_SCHED_BATTERY] == 1800, "earliest: others kept");
	/* 0062's piano-sleep-max 30 s first: a "timer" wake, the schedule untouched */
	CHECK(suspend(&s, NOW + 900, 30, true, &kind) == 30 && kind == PIANO_SCHED_NONE, "timer first");
	CHECK(s.at[PIANO_SCHED_AUTOWAKE] == NOW + 4000, "timer first: autowake used");
	/* equal: the timer keeps its meaning */
	struct piano_sched t = fresh();
	piano_sched_set(&t, true, PIANO_SCHED_BATTERY, 600, NOW);
	CHECK(suspend(&t, NOW, 600, true, &kind) == 600 && kind == PIANO_SCHED_NONE, "tie with the timer");
	/* ties among kinds: relative, autowake, maintenance, sleepservice, battery */
	struct piano_sched u = fresh();
	piano_sched_set(&u, true, PIANO_SCHED_BATTERY, 600, NOW);
	piano_sched_set(&u, true, PIANO_SCHED_SLEEPSERVICE, NOW + 600, NOW);
	piano_sched_set(&u, true, PIANO_SCHED_MAINTENANCE, NOW + 600, NOW);
	CHECK(suspend(&u, NOW, 0, true, &kind) == 600 && kind == PIANO_SCHED_MAINTENANCE, "tie: maintenance before sleepservice");
	piano_sched_set(&u, true, PIANO_SCHED_AUTOWAKE, NOW + 600, NOW);
	piano_sched_set(&u, true, PIANO_SCHED_RELATIVE, 600, NOW);
	CHECK(suspend(&u, NOW, 0, true, &kind) == 600 && kind == PIANO_SCHED_RELATIVE, "tie: relative first");
	CHECK(suspend(&u, NOW, 0, true, &kind) == 600 && kind == PIANO_SCHED_AUTOWAKE, "tie: then autowake");
	CHECK(suspend(&u, NOW, 0, true, &kind) == 600 && kind == PIANO_SCHED_SLEEPSERVICE, "tie: then sleepservice");
	CHECK(suspend(&u, NOW, 0, true, &kind) == 600 && kind == PIANO_SCHED_BATTERY, "tie: then battery");
}

/* A key (or the cover) before the scheduled time: not "rtc", and the calendar alarm stays armed for the next sleep. */
static void
test_key_first_keeps_alarm(void)
{
	struct piano_sched s = fresh();
	piano_sched_set(&s, true, PIANO_SCHED_MAINTENANCE, NOW + 3600, NOW);
	uint32_t kind = 0;
	CHECK(suspend(&s, NOW, 0, false, &kind) == 3600 && kind == PIANO_SCHED_NONE, "key first");
	CHECK(s.at[PIANO_SCHED_MAINTENANCE] == NOW + 3600 && s.fired[PIANO_SCHED_MAINTENANCE] == 0, "key first: alarm lost");
	CHECK(suspend(&s, NOW + 600, 0, true, &kind) == 3000 && kind == PIANO_SCHED_MAINTENANCE, "the next sleep: 3000 s");
}

/* A replace and a clear; unknown kinds refused without a change; the 32-bit limit saturates. */
static void
test_replace_clear_bounds(void)
{
	struct piano_sched s = fresh();
	piano_sched_set(&s, true, PIANO_SCHED_MAINTENANCE, NOW + 3600, NOW);
	piano_sched_set(&s, true, PIANO_SCHED_MAINTENANCE, NOW + 60, NOW);
	CHECK(s.at[PIANO_SCHED_MAINTENANCE] == NOW + 60, "replace");
	CHECK(piano_sched_set(&s, true, PIANO_SCHED_MAINTENANCE, 0, NOW) == PIANO_SCHED_CLEARED && s.at[PIANO_SCHED_MAINTENANCE] == 0
	    && s.clears == 1, "clear");
	CHECK(piano_sched_set(&s, true, PIANO_SCHED_KINDS, NOW + 60, NOW) == PIANO_SCHED_BAD, "kind 6 accepted");
	CHECK(piano_sched_set(&s, true, 0xffffffffu, NOW + 60, NOW) == PIANO_SCHED_BAD, "kind ~0 accepted");
	piano_sched_set(&s, true, PIANO_SCHED_AUTOWAKE, NOW + 0x1ffffffffull, NOW);
	uint32_t kind = 0;
	CHECK(suspend(&s, NOW, 0, true, &kind) == PIANO_SCHED_LIMIT_MAX_S, "saturation");
	for (uint32_t k = 0; k <= PIANO_SCHED_KINDS; k++) {
		CHECK(strlen(piano_sched_kind_name(k)) > 0, "name %u", k);
	}
	CHECK(!strcmp(piano_sched_kind_name(PIANO_SCHED_MAINTENANCE), "maintenance"), "maintenance name");
}

/* An aborted or cancelled suspend: no scheduled wake reported (piano_sched_after with a reason other than the timer). */
static void
test_aborted(void)
{
	struct piano_sched s = fresh();
	piano_sched_set(&s, true, PIANO_SCHED_SLEEPSERVICE, NOW + 100, NOW);
	uint32_t k = 0;
	const uint32_t in = piano_sched_pick(&s, NOW, &k);
	bool first = false;
	(void)piano_sched_limit(0, in, k, &first);
	CHECK(piano_sched_woke(&s, false, first, k) == PIANO_SCHED_NONE && s.last_kind == PIANO_SCHED_NONE, "aborted: a kind");
	CHECK(s.at[PIANO_SCHED_SLEEPSERVICE] == NOW + 100, "aborted: calendar used up");
}

int
main(void)
{
	test_off();
	test_query();
	test_calendar_deadline();
	test_calendar_elapsed();
	test_calendar_past_and_stale();
	test_no_calendar();
	test_relative();
	test_battery();
	test_earliest_and_timer();
	test_key_first_keeps_alarm();
	test_replace_clear_bounds();
	test_aborted();
	printf("piano_sleep_sched_policy: %d checks, %d failures\n", checks, failures);
	return failures ? 1 : 0;
}
