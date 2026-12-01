// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, Leo Zhang. All rights reserved.
/*
 * piano (k27 0088): piano-sleep-sched=1, the scheduled wakes of macOS for the suspend-to-idle of k27 0062, as plain inline C so
 * that it is host-tested (UniXNU-piano tooling/k27/piano-pm: this file byte for byte, and test_piano_sleep_sched_policy.c).
 * No kernel headers.
 *
 * On a Mac the RTC alarm is the platform's: IOPMrootDomain relays powerd's schedule (the PM settings AutoWakeCalendarDate,
 * MaintenanceWakeCalendarDate, SleepServiceWakeCalendarDate, WakeRelativeToSleep) to the settings controller a platform driver
 * registered, which programs the RTC; at the wake that driver claims "rtc" and IOPMrootDomain publishes the WakeType of the
 * setting that armed it. Here the controller is PianoPolicy's, the "RTC" is this table, read at each suspend's entry, and the
 * alarm is 0062's own timer (the poll loop's limit). One slot per kind:
 *   AUTOWAKE, MAINTENANCE, SLEEPSERVICE  an absolute calendar time (UTC seconds, IOPMConvertCalendarToSeconds); a time already
 *                                        past at a suspend's entry is dropped (stale), as a Mac's RTC never fires for it; used up
 *                                        when it fires;
 *   RELATIVE                             seconds after the next suspend's entry (WakeRelativeToSleep): that suspend uses it up,
 *                                        whatever its outcome, as IOPMrootDomain forgets _debugWakeSeconds at every wake;
 *   BATTERY                              the platform's own (L3, PianoPower): every S seconds while asleep, for as long as it is
 *                                        set (PianoPower sets it on battery, clears it on external power); never used up.
 * The suspend's timer is the earliest of them and of 0062's / 0082's timer (piano-sleep-max, machdep.piano_sleep_max_next): when
 * a scheduled kind is first, the wake reason is "rtc" and the kind names the WakeType IOPMrootDomain publishes; when 0062's timer
 * is first (or equal), the wake is 0062's "timer" as before. Without piano-sleep-sched=1 nothing is armed and nothing changes.
 */
#ifndef PIANO_SLEEP_SCHED_POLICY_H
#define PIANO_SLEEP_SCHED_POLICY_H

#include <stdbool.h>
#include <stdint.h>

#define PIANO_SCHED_NONE          0u     /* a query: set answers ARMED-or-OFF without changing anything */
#define PIANO_SCHED_AUTOWAKE      1u     /* kIOPMSettingAutoWakeCalendarKey (pmset schedule wake): UTC s */
#define PIANO_SCHED_MAINTENANCE   2u     /* kIOPMSettingMaintenanceWakeCalendarKey: UTC s */
#define PIANO_SCHED_SLEEPSERVICE  3u     /* kIOPMSettingSleepServiceWakeCalendarKey: UTC s */
#define PIANO_SCHED_RELATIVE      4u     /* kIOPMSettingDebugWakeRelativeKey (pmset relative wake): s after the next entry */
#define PIANO_SCHED_BATTERY       5u     /* the platform's battery check (PianoPower, L3): every S s while asleep */
#define PIANO_SCHED_KINDS         6u

#define PIANO_SCHED_RELATIVE_MAX_S  (366u * 86400u)
#define PIANO_SCHED_BATTERY_MIN_S   60u
#define PIANO_SCHED_BATTERY_MAX_S   86400u
#define PIANO_SCHED_CAL_MIN         1600000000ull   /* 2020: an earlier calendar value is not a date (or the calendar is not up) */
#define PIANO_SCHED_LIMIT_MAX_S     0xfffffff0u     /* the loop's limit is seconds in 32 bits */

/* piano_sched_set's answers (IOPMrootDomain's "piano-sleep-sched": Success, Success, Unsupported, BadArgument, NotReady) */
#define PIANO_SCHED_ARMED         0      /* armed (a new value replaces the slot's), or a query on a boot that has it */
#define PIANO_SCHED_CLEARED       1      /* 0 written: the slot is empty */
#define PIANO_SCHED_OFF           2      /* no piano-sleep-sched=1 (or no piano-sleep) on this boot: nothing changed */
#define PIANO_SCHED_BAD           3      /* an unknown kind, or a value out of the kind's bounds: nothing changed */
#define PIANO_SCHED_PAST          4      /* a calendar time not after now: the slot is empty (as a Mac's RTC, it would never fire) */

struct piano_sched {
	uint64_t at[PIANO_SCHED_KINDS];      /* calendar kinds: UTC s; RELATIVE, BATTERY: s; 0: empty */
	uint64_t sets, clears, refused, past;
	uint64_t fired[PIANO_SCHED_KINDS], stale[PIANO_SCHED_KINDS];
	uint32_t last_kind;                  /* the kind of the last suspend's wake when it was scheduled, else NONE */
};

static inline bool
piano_sched_calendar_kind(uint32_t kind)
{
	return kind == PIANO_SCHED_AUTOWAKE || kind == PIANO_SCHED_MAINTENANCE || kind == PIANO_SCHED_SLEEPSERVICE;
}

static inline const char *
piano_sched_kind_name(uint32_t kind)
{
	switch (kind) {
	case PIANO_SCHED_AUTOWAKE: return "autowake";
	case PIANO_SCHED_MAINTENANCE: return "maintenance";
	case PIANO_SCHED_SLEEPSERVICE: return "sleepservice";
	case PIANO_SCHED_RELATIVE: return "relative";
	case PIANO_SCHED_BATTERY: return "battery-check";
	default: return "none";
	}
}

/* A controller's write: KIND, VALUE (0 clears), NOW_UTC the calendar now. ON: piano-sleep-sched=1 with piano-sleep. */
static inline int
piano_sched_set(struct piano_sched *s, bool on, uint32_t kind, uint64_t value, uint64_t now_utc)
{
	if (!on) {
		s->refused++;
		return PIANO_SCHED_OFF;
	}
	if (kind == PIANO_SCHED_NONE) {
		return PIANO_SCHED_ARMED;
	}
	if (kind >= PIANO_SCHED_KINDS) {
		s->refused++;
		return PIANO_SCHED_BAD;
	}
	if (value == 0) {
		if (s->at[kind] != 0) {
			s->clears++;
		}
		s->at[kind] = 0;
		return PIANO_SCHED_CLEARED;
	}
	if (piano_sched_calendar_kind(kind)) {
		if (value < PIANO_SCHED_CAL_MIN) {
			s->refused++;
			return PIANO_SCHED_BAD;
		}
		if (value <= now_utc) {
			s->at[kind] = 0;
			s->past++;
			return PIANO_SCHED_PAST;
		}
	} else if (kind == PIANO_SCHED_RELATIVE) {
		if (value > PIANO_SCHED_RELATIVE_MAX_S) {
			s->refused++;
			return PIANO_SCHED_BAD;
		}
	} else if (value < PIANO_SCHED_BATTERY_MIN_S || value > PIANO_SCHED_BATTERY_MAX_S) {
		s->refused++;
		return PIANO_SCHED_BAD;
	}
	s->at[kind] = value;
	s->sets++;
	return PIANO_SCHED_ARMED;
}

/*
 * A suspend's entry (NOW_UTC the calendar now; a calendar before PIANO_SCHED_CAL_MIN leaves the calendar kinds armed but unused):
 * the seconds to the earliest scheduled wake (0: none) and its KIND. Calendar kinds already due are dropped (stale); RELATIVE is
 * used up here whether or not it is the earliest. On equal times the order is RELATIVE, AUTOWAKE, MAINTENANCE, SLEEPSERVICE,
 * BATTERY (a debug wake overrides as in IOPMrootDomain's recordRTCAlarm, then the user's own alarm before the dark ones).
 */
static inline uint32_t
piano_sched_pick(struct piano_sched *s, uint64_t now_utc, uint32_t *kind)
{
	static const uint32_t order[] = {
		PIANO_SCHED_RELATIVE, PIANO_SCHED_AUTOWAKE, PIANO_SCHED_MAINTENANCE, PIANO_SCHED_SLEEPSERVICE, PIANO_SCHED_BATTERY,
	};
	uint64_t best = 0;
	uint32_t best_kind = PIANO_SCHED_NONE;
	const bool calendar = now_utc >= PIANO_SCHED_CAL_MIN;
	for (unsigned i = 0; i < sizeof(order) / sizeof(order[0]); i++) {
		const uint32_t k = order[i];
		if (s->at[k] == 0) {
			continue;
		}
		uint64_t in;
		if (piano_sched_calendar_kind(k)) {
			if (!calendar) {
				continue;
			}
			if (s->at[k] <= now_utc) {
				s->at[k] = 0;
				s->stale[k]++;
				continue;
			}
			in = s->at[k] - now_utc;
		} else {
			in = s->at[k];
			if (k == PIANO_SCHED_RELATIVE) {
				s->at[k] = 0;
			}
		}
		if (in > PIANO_SCHED_LIMIT_MAX_S) {
			in = PIANO_SCHED_LIMIT_MAX_S;
		}
		if (best_kind == PIANO_SCHED_NONE || in < best) {
			best = in;
			best_kind = k;
		}
	}
	*kind = best_kind;
	return (uint32_t)best;
}

/*
 * This suspend's limit (s, 0 none) from 0062's / 0082's TIMER_S and the scheduled wake SCHED_S of SCHED_KIND; *FIRST: the
 * scheduled wake comes first (strictly earlier: on a tie 0062's timer keeps its meaning).
 */
static inline uint32_t
piano_sched_limit(uint32_t timer_s, uint32_t sched_s, uint32_t sched_kind, bool *first)
{
	*first = sched_kind != PIANO_SCHED_NONE && sched_s != 0 && (timer_s == 0 || sched_s < timer_s);
	return *first ? sched_s : timer_s;
}

/* After the wake: WOKE_BY_LIMIT is the loop's timer; FIRST/KIND from piano_sched_limit. The calendar kinds are used up. */
static inline uint32_t
piano_sched_woke(struct piano_sched *s, bool woke_by_limit, bool first, uint32_t kind)
{
	if (!woke_by_limit || !first || kind == PIANO_SCHED_NONE || kind >= PIANO_SCHED_KINDS) {
		s->last_kind = PIANO_SCHED_NONE;
		return PIANO_SCHED_NONE;
	}
	if (piano_sched_calendar_kind(kind)) {
		s->at[kind] = 0;
	}
	s->fired[kind]++;
	s->last_kind = kind;
	return kind;
}

#endif /* PIANO_SLEEP_SCHED_POLICY_H */
