// SPDX-License-Identifier: BSD-2-Clause-Patent
// piano's PMIC RTC: the SDAM offset cell follows the clock (docs/drivers/rtc.md §10). Plain C, no allocation, no I/O of its own;
// include PmicRtc.h first. PianoPower decides with this, and writes the cell under the SPMI lock every kext shares.
//
// The RTC_RW count (APID owned by EE 4 on piano: never written from EE 0) restarts from 0 when the battery drains completely
// (2026-11-23 18:00: 994232 -> 0). A fixed piano-rtc-offset then dates every later boot early by the time lost (12 days on
// 2026-11-30, until timed stepped the clock by 1028760 s). Linux's rtc-pm8xxx without allow-set-time does what this does (read
// as the specification only): offset = the clock - count goes into the 4-byte SDAM cell 0x72, and the next boot reads count +
// cell (k27 0060 with piano-rtc=1 and no piano-rtc-offset: build-esp.py --rtc-offset sdam).
#ifndef PIANO_PMIC_RTC_STORE_H
#define PIANO_PMIC_RTC_STORE_H
#ifndef PIANO_PMIC_RTC_H
#error "include PmicRtc.h first"
#endif

/* The count has a 1 s resolution and is read a few ms before the clock: a clock within 1 s of count + cell changes nothing. */
#define PIANO_RTC_STORE_MIN_DELTA 2u

/* With the clock at utc (seconds since 1970) and the count at count: 1 and *offset = the cell to store when utc is a date (a clock
 * at 1970, before settime.sh or timed, or past 2100 is never stored) that differs from count + cell by PIANO_RTC_STORE_MIN_DELTA
 * seconds or more (a set, timed's step, or the two crystals' drift); else 0 and *offset untouched. */
static inline int piano_rtc_store_wanted(uint64_t utc, uint32_t cell, uint32_t count, uint32_t *offset)
{
	if (utc >= PIANO_RTC_UTC_MAX || !piano_rtc_plausible((uint32_t)utc)) {
		return 0;
	}
	const uint32_t want = (uint32_t)utc - count;   /* modulo 2^32, as piano_rtc_utc adds it back */
	const uint32_t diff = want - cell;
	const uint32_t mag = (diff & 0x80000000u) ? 0u - diff : diff;
	if (mag < PIANO_RTC_STORE_MIN_DELTA) {
		return 0;
	}
	*offset = want;
	return 1;
}

#endif
