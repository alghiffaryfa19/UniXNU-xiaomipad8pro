// SPDX-License-Identifier: GPL-2.0-or-later
// Host test of k27 0080's decisions (piano_orderly_policy.h): when the orderly reboot(2) path sets the restart reason normal under
// an armed boot guard, and its claim on 0069's restart word against the guard's health decision and PianoDwc3's "reset fastboot",
// single-threaded in every order and with three threads racing.
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include "piano_orderly_policy.h"

static int failures;

#define CHECK(cond) do { if (!(cond)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); failures++; } } while (0)

static void
test_decide(void)
{
	/* the analysis' cases: armed + milestone -> normal; no milestone -> unchanged; panic, off, piano-reset-to -> unchanged */
	CHECK(piano_orderly_decide(true, true, false, true, 1234, false) == PIANO_ORDERLY_NORMAL);
	CHECK(piano_orderly_decide(true, true, false, true, 0, false) == PIANO_ORDERLY_NO_MILESTONE);
	CHECK(piano_orderly_decide(true, true, false, false, 0, false) == PIANO_ORDERLY_NORMAL);   /* exec=none: uptime only */
	CHECK(piano_orderly_decide(true, true, false, true, 1234, true) == PIANO_ORDERLY_PANIC);
	CHECK(piano_orderly_decide(true, false, false, true, 1234, false) == PIANO_ORDERLY_OFF);
	CHECK(piano_orderly_decide(true, true, true, true, 1234, false) == PIANO_ORDERLY_KEEP);
	/* every combination: NORMAL only when armed, on, not kept, not a panic, and the milestone seen (or none needed); never
	 * anything but NONE when the guard is not armed */
	for (int bits = 0; bits < 64; bits++) {
		bool armed = bits & 1, on = bits & 2, keep = bits & 4, need = bits & 8, seen = bits & 16, panic = bits & 32;
		enum piano_orderly_action a = piano_orderly_decide(armed, on, keep, need, seen ? 5 : 0, panic);
		CHECK((a == PIANO_ORDERLY_NORMAL) == (armed && on && !keep && !panic && (!need || seen)));
		CHECK(armed || a == PIANO_ORDERLY_NONE);
		CHECK(!armed || a != PIANO_ORDERLY_NONE);
	}
}

/* One boot's writers of the reason: G the guard's health decision (enter, write 0, leave), O the orderly path (claim, write 0,
 * release), F PianoDwc3's "reset fastboot" (mark, wait while a guard write is in flight, write 2), H PEHaltRestart (mark only). */
struct sim {
	uint32_t word;
	int reason;
	int writes0;
};

static void
sim_guard(struct sim *s)
{
	if (piano_restart_guard_enter(&s->word)) {
		s->reason = 0;
		s->writes0++;
		piano_restart_guard_leave(&s->word);
	}
}

static bool
sim_orderly(struct sim *s)
{
	if (!piano_orderly_claim(&s->word)) {
		return false;
	}
	s->reason = 0;
	s->writes0++;
	piano_orderly_release(&s->word);
	return true;
}

static void
sim_fastboot(struct sim *s)
{
	(void)piano_restart_mark(&s->word);
	CHECK(!piano_restart_guard_busy(&s->word));
	s->reason = 2;
}

static void
test_sequences(void)
{
	/* O alone: writes, and leaves the word STARTED (no WRITING), so the 180 s decision does not write again */
	struct sim s = {0, 2, 0};
	CHECK(sim_orderly(&s));
	CHECK(s.word == PIANO_RESTART_STARTED && s.reason == 0 && s.writes0 == 1);
	CHECK(piano_restart_is_started(&s.word) && !piano_restart_guard_busy(&s.word));
	sim_guard(&s);
	CHECK(s.writes0 == 1);
	CHECK(!sim_orderly(&s));                 /* a second reboot(2) (EBUSY path) never writes */
	/* PEHaltRestart after O: marks again, nothing changes */
	(void)piano_restart_mark(&s.word);
	CHECK(s.word == PIANO_RESTART_STARTED && s.reason == 0);

	/* F first ("reset fastboot" before the reboot): O must leave bootloader */
	s = (struct sim){0, 2, 0};
	sim_fastboot(&s);
	CHECK(!sim_orderly(&s));
	CHECK(s.reason == 2 && s.writes0 == 0);

	/* G first (health at 180 s), then O: G does not mark the restart begun, so O claims and writes 0 again (the same value),
	 * then the restart is begun */
	s = (struct sim){0, 2, 0};
	sim_guard(&s);
	CHECK(s.reason == 0 && s.word == 0);
	CHECK(sim_orderly(&s));
	CHECK(s.reason == 0 && s.word == PIANO_RESTART_STARTED);

	/* a guard write in flight: O is refused and the guard's write (0) lands */
	s = (struct sim){0, 2, 0};
	CHECK(piano_restart_guard_enter(&s.word));
	CHECK(!piano_orderly_claim(&s.word));
	s.reason = 0;
	piano_restart_guard_leave(&s.word);
	CHECK(s.reason == 0 && s.word == 0);

	/* O mid-write: F marks, waits for the claim to be left (busy), then writes 2: bootloader wins, as for the guard */
	s = (struct sim){0, 2, 0};
	CHECK(piano_orderly_claim(&s.word));
	(void)piano_restart_mark(&s.word);
	CHECK(piano_restart_guard_busy(&s.word));
	s.reason = 0;
	piano_orderly_release(&s.word);
	CHECK(!piano_restart_guard_busy(&s.word));
	s.reason = 2;
	CHECK(s.word == PIANO_RESTART_STARTED && s.reason == 2);
}

/* Three threads per round: the guard's decision, the orderly path, and PianoDwc3's "reset fastboot" (in half the rounds). Each
 * writer's write is recorded under the claim; F waits while the word is busy, as piano_restart_begin(WAIT) does. The invariants:
 * at most one claimed write at a time, no claimed write after STARTED was set by F, and F's bootloader is the last word. */
struct race {
	uint32_t word;
	int start;
	int inside;
	int overlap;
	int late;
	int fastboot_done;
	int reason;
	bool with_fastboot;
};

static void
race_write0(struct race *r)
{
	if (__atomic_fetch_add(&r->inside, 1, __ATOMIC_ACQ_REL) != 0) {
		__atomic_store_n(&r->overlap, 1, __ATOMIC_RELAXED);
	}
	if (__atomic_load_n(&r->fastboot_done, __ATOMIC_ACQUIRE)) {
		__atomic_store_n(&r->late, 1, __ATOMIC_RELAXED);
	}
	__atomic_store_n(&r->reason, 0, __ATOMIC_RELEASE);
	__atomic_fetch_sub(&r->inside, 1, __ATOMIC_ACQ_REL);
}

static void
race_wait(struct race *r)
{
	while (!__atomic_load_n(&r->start, __ATOMIC_ACQUIRE)) {
		sched_yield();
	}
}

static void *
race_guard(void *arg)
{
	struct race *r = arg;
	race_wait(r);
	if (piano_restart_guard_enter(&r->word)) {
		race_write0(r);
		piano_restart_guard_leave(&r->word);
	}
	return NULL;
}

static void *
race_orderly(void *arg)
{
	struct race *r = arg;
	race_wait(r);
	if (piano_orderly_claim(&r->word)) {
		race_write0(r);
		piano_orderly_release(&r->word);
	}
	return NULL;
}

static void *
race_fastboot(void *arg)
{
	struct race *r = arg;
	race_wait(r);
	(void)piano_restart_mark(&r->word);
	while (piano_restart_guard_busy(&r->word)) {
		sched_yield();
	}
	__atomic_store_n(&r->reason, 2, __ATOMIC_RELEASE);
	__atomic_store_n(&r->fastboot_done, 1, __ATOMIC_RELEASE);
	return NULL;
}

static void
test_race(void)
{
	for (int round = 0; round < 4000; round++) {
		struct race r = {.reason = 2, .with_fastboot = (round & 1) != 0};
		pthread_t t[3];
		int n = 0;
		CHECK(pthread_create(&t[n++], NULL, race_guard, &r) == 0);
		CHECK(pthread_create(&t[n++], NULL, race_orderly, &r) == 0);
		if (r.with_fastboot) {
			CHECK(pthread_create(&t[n++], NULL, race_fastboot, &r) == 0);
		}
		__atomic_store_n(&r.start, 1, __ATOMIC_RELEASE);
		for (int i = 0; i < n; i++) {
			pthread_join(t[i], NULL);
		}
		CHECK(!r.overlap);
		CHECK(!r.late);
		CHECK(r.reason == (r.with_fastboot ? 2 : 0));
		CHECK(r.word == PIANO_RESTART_STARTED || (!r.with_fastboot && r.word == 0));
		CHECK(!piano_restart_guard_busy(&r.word));
		if (failures) {
			fprintf(stderr, "race round %d\n", round);
			return;
		}
	}
}

int
main(void)
{
	test_decide();
	test_sequences();
	test_race();
	if (failures) {
		fprintf(stderr, "%d failures\n", failures);
		return 1;
	}
	printf("piano_orderly_policy: ok\n");
	return 0;
}
