// SPDX-License-Identifier: BSD-2-Clause-Patent
// PianoPolicy's PM settings controller for macOS's scheduled wakes (piano-sleep-sched=1, k27 0088; docs/policy.md section 14),
// portable so that it is host-tested (tests/sched_host.cpp). On a Mac the RTC driver registers IOPMrootDomain's settings
// controller for the wake calendar keys and programs its alarm; here the controller turns each setting into the kind and value
// of the kernel's table of scheduled wakes (IOPMrootDomain's "piano-sleep-sched"; osfmk/arm64/piano_sleep_sched_policy.h), whose
// earliest entry is the next suspend's timer. Nothing in macOS changes: powerd, pmset and IOPMrootDomain do what they always do.
//
//   WakeByCalendarDate (pmset schedule wake), MaintenanceWakeCalendarDate, SleepServiceWakeCalendarKey: an IOPMCalendarStruct
//       (OSData, its exact size), a UTC calendar date; year 0 clears the slot (as IOPMrootDomain's recordRTCAlarm takes it).
//   WakeRelativeToSleep (pmset relative wake): an OSNumber of seconds after the next sleep; 0 clears.
#ifndef PIANO_POLICY_PM_SCHEDULE_H
#define PIANO_POLICY_PM_SCHEDULE_H
#include <stddef.h>
#include <stdint.h>
#include <string.h>

namespace pianopolicy {

// The kinds, as the kernel numbers them (piano_sleep_sched_policy.h's PIANO_SCHED_*).
enum : uint32_t { kSchedNone = 0, kSchedAutoWake = 1, kSchedMaintenance = 2, kSchedSleepService = 3, kSchedRelative = 4 };

// The settings, by IOPM.h / IOPMPrivate.h's names (the kext checks them against the macros).
constexpr const char *kSchedKeyAutoWake = "WakeByCalendarDate";
constexpr const char *kSchedKeyMaintenance = "MaintenanceWakeCalendarDate";
constexpr const char *kSchedKeySleepService = "SleepServiceWakeCalendarKey";
constexpr const char *kSchedKeyRelative = "WakeRelativeToSleep";

// IOPMCalendarStruct's layout (IOPM.h): the kext static_asserts that the two agree.
struct SchedCalendar {
  uint32_t year;
  uint8_t month, day, hour, minute, second, selector;
};

inline uint32_t schedKind(const char *key)
{
  if (!key) return kSchedNone;
  if (!strcmp(key, kSchedKeyAutoWake)) return kSchedAutoWake;
  if (!strcmp(key, kSchedKeyMaintenance)) return kSchedMaintenance;
  if (!strcmp(key, kSchedKeySleepService)) return kSchedSleepService;
  if (!strcmp(key, kSchedKeyRelative)) return kSchedRelative;
  return kSchedNone;
}

inline const char *schedKindName(uint32_t kind)
{
  switch (kind) {
    case kSchedAutoWake: return "autowake";
    case kSchedMaintenance: return "maintenance";
    case kSchedSleepService: return "sleepservice";
    case kSchedRelative: return "relative";
    default: return "none";
  }
}

// Days from 1970-01-01 to Y-M-D in the proleptic Gregorian calendar (valid for any year >= 1970).
inline int64_t schedDaysFromCivil(int64_t y, unsigned m, unsigned d)
{
  y -= m <= 2;
  const int64_t era = (y >= 0 ? y : y - 399) / 400;
  const unsigned yoe = unsigned(y - era * 400);
  const unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
  const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
  return era * 146097 + int64_t(doe) - 719468;
}

inline unsigned schedDaysInMonth(uint32_t year, unsigned month)
{
  static const unsigned days[12] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
  const bool leap = (year % 4 == 0 && year % 100 != 0) || year % 400 == 0;
  return month == 2 && leap ? 29 : days[month - 1];
}

// A calendar date to UTC seconds; false for a field out of range (the year 1970..9999).
inline bool schedCalendarToUtc(const SchedCalendar &c, uint64_t *utc)
{
  if (c.year < 1970 || c.year > 9999 || c.month < 1 || c.month > 12 || c.day < 1 || c.day > schedDaysInMonth(c.year, c.month) ||
      c.hour > 23 || c.minute > 59 || c.second > 59)
    return false;
  *utc = uint64_t(schedDaysFromCivil(c.year, c.month, c.day)) * 86400u + c.hour * 3600u + c.minute * 60u + c.second;
  return true;
}

// One setting as IOPMrootDomain hands it over: KEY, and either DATA/LEN (an OSData) or NUMBER (an OSNumber, HAS_NUMBER).
// ok: the kernel gets {kind, value} (value 0 clears); !ok: refused (why), nothing sent, and the controller answers an error so
// that IOPMrootDomain's recordRTCAlarm does not record it either.
struct SchedRequest {
  bool ok = false;
  uint32_t kind = kSchedNone;
  uint64_t value = 0;
  const char *why = "";
};

inline SchedRequest schedDecode(const char *key, const void *data, size_t len, bool hasNumber, uint64_t number)
{
  SchedRequest r;
  r.kind = schedKind(key);
  if (r.kind == kSchedNone) {
    r.why = "not a wake setting";
    return r;
  }
  if (r.kind == kSchedRelative) {
    if (!hasNumber) {
      r.why = "WakeRelativeToSleep is not a number";
      return r;
    }
    r.ok = true;
    r.value = number;
    r.why = number ? "seconds after the next sleep" : "cleared";
    return r;
  }
  if (!data || len != sizeof(SchedCalendar)) {
    r.why = "not a calendar (IOPMCalendarStruct)";
    return r;
  }
  SchedCalendar c;
  memcpy(&c, data, sizeof c);
  if (c.year == 0) {
    r.ok = true;
    r.value = 0;
    r.why = "cleared (year 0)";
    return r;
  }
  if (!schedCalendarToUtc(c, &r.value)) {
    r.value = 0;
    r.why = "a calendar field out of range";
    return r;
  }
  r.ok = true;
  r.why = "a calendar date (UTC)";
  return r;
}

}  // namespace pianopolicy
#endif
