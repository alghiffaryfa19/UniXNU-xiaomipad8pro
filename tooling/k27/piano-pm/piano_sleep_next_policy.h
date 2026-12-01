/*
 * piano (k27 0082): machdep.piano_sleep_max_next, a one-shot timer wake for the next suspend, as plain inline C so that it is
 * host-tested (UniXNU-piano tooling/k27/piano-pm: this file byte for byte, and test_piano_sleep_next_policy.c). No kernel headers.
 *
 * piano-sleep-max is a boot argument read once, so a boot without it (the installed profile: piano-sleep-max=0) wakes only on
 * the power key, the cover or a cover key, and no unattended sleep test can run on it. Root writes S seconds (10..600) to
 * machdep.piano_sleep_max_next: the next suspend wakes after S s by the timer (0062's own timer: the poll loop's limit), in place
 * of the boot argument's value for that suspend. The next suspend attempt takes the value whatever its outcome (woken, aborted,
 * cancelled), so it never reaches a later sleep; writing 0 clears it; an arm that no suspend has taken within
 * PIANO_SLEEP_NEXT_TTL_S of the write is dropped (a test that died between its arm and its sleep cannot wake the owner's next
 * cover-closed sleep). A value outside the bounds, or a boot without piano-sleep=1, is refused and changes nothing. Unset, the
 * suspend's limit is the boot argument's, as before.
 */
#ifndef PIANO_SLEEP_NEXT_POLICY_H
#define PIANO_SLEEP_NEXT_POLICY_H

#include <stdbool.h>
#include <stdint.h>

#define PIANO_SLEEP_NEXT_MIN_S  10u
#define PIANO_SLEEP_NEXT_MAX_S  600u
#define PIANO_SLEEP_NEXT_TTL_S  600u     /* an arm no suspend has taken within this is dropped */

/* piano_sleep_next_set's answers (the sysctl: 0, 0, EINVAL, ENOTSUP) */
#define PIANO_NEXT_ARMED        0        /* armed, or armed again (a new value, the TTL from now) */
#define PIANO_NEXT_CLEARED      1        /* 0 written: nothing armed now */
#define PIANO_NEXT_RANGE        2        /* outside 0 and MIN..MAX: refused, nothing changed */
#define PIANO_NEXT_OFF          3        /* no piano-sleep on this boot: refused, nothing changed */

struct piano_sleep_next {
	uint32_t armed_s;                /* 0: nothing armed */
	uint64_t armed_at;               /* the caller's clock at the arm (any monotonic unit; the TTL in the same unit) */
	uint32_t was_s;                  /* set's and drop's report: the value armed before the call */
	uint64_t arms, taken, cleared, dropped, refused;
};

/* An arm older than TTL (caller's units) is dropped; true when it was (WAS_S has its value). */
static inline bool
piano_sleep_next_expire(struct piano_sleep_next *n, uint64_t now, uint64_t ttl)
{
	if (n->armed_s == 0 || now - n->armed_at < ttl) {
		return false;
	}
	n->was_s = n->armed_s;
	n->armed_s = 0;
	n->dropped++;
	return true;
}

/* A write of VALUE (the sysctl's int). SLEEP_ON: piano-sleep=1 on this boot. WAS_S: the value armed before (0 none). */
static inline int
piano_sleep_next_set(struct piano_sleep_next *n, bool sleep_on, int64_t value, uint64_t now, uint64_t ttl)
{
	(void)piano_sleep_next_expire(n, now, ttl);
	n->was_s = n->armed_s;
	if (!sleep_on) {
		n->refused++;
		return PIANO_NEXT_OFF;
	}
	if (value == 0) {
		if (n->armed_s != 0) {
			n->cleared++;
		}
		n->armed_s = 0;
		return PIANO_NEXT_CLEARED;
	}
	if (value < (int64_t)PIANO_SLEEP_NEXT_MIN_S || value > (int64_t)PIANO_SLEEP_NEXT_MAX_S) {
		n->refused++;
		return PIANO_NEXT_RANGE;
	}
	n->armed_s = (uint32_t)value;
	n->armed_at = now;
	n->arms++;
	return PIANO_NEXT_ARMED;
}

/* The sysctl's read: what the next suspend would take now (0 none); an expired arm is dropped. */
static inline uint32_t
piano_sleep_next_peek(struct piano_sleep_next *n, uint64_t now, uint64_t ttl)
{
	(void)piano_sleep_next_expire(n, now, ttl);
	return n->armed_s;
}

/* A suspend's entry: the armed value for this suspend (0 none), and nothing armed after it. */
static inline uint32_t
piano_sleep_next_take(struct piano_sleep_next *n, uint64_t now, uint64_t ttl)
{
	(void)piano_sleep_next_expire(n, now, ttl);
	const uint32_t s = n->armed_s;
	if (s != 0) {
		n->armed_s = 0;
		n->taken++;
	}
	return s;
}

/* This suspend's timer (s, 0 none): the one-shot TAKEN when there is one, else the boot argument's BOOT_MAX. */
static inline uint32_t
piano_sleep_limit_s(uint32_t boot_max, uint32_t taken)
{
	return taken != 0 ? taken : boot_max;
}

#endif /* PIANO_SLEEP_NEXT_POLICY_H */
