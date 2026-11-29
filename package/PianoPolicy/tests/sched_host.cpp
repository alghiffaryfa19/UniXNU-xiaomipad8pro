// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host tests of PmSchedule.h: PianoPolicy's PM settings controller for macOS's scheduled wakes (piano-sleep-sched=1, k27 0088).
// The calendar's UTC seconds against the host's timegm() over 1970..2399 (leap days, century rules, every month end), the clear
// (year 0, value 0), every refusal (unknown key, wrong type, wrong size, a field out of range), and the four keys' kinds.
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <initializer_list>
#include "PmSchedule.h"

using namespace pianopolicy;

static int failures, checks;
#define CHECK(cond, ...) do { ++checks; if (!(cond)) { ++failures; std::printf("FAIL %s:%d: ", __FILE__, __LINE__); \
  std::printf(__VA_ARGS__); std::printf("\n"); } } while (0)

static SchedCalendar cal(uint32_t y, uint8_t mo, uint8_t d, uint8_t h, uint8_t mi, uint8_t s, uint8_t sel = 0)
{
  SchedCalendar c;
  std::memset(&c, 0, sizeof c);
  c.year = y; c.month = mo; c.day = d; c.hour = h; c.minute = mi; c.second = s; c.selector = sel;
  return c;
}

static uint64_t hostUtc(uint32_t y, unsigned mo, unsigned d, unsigned h, unsigned mi, unsigned s)
{
  struct tm t;
  std::memset(&t, 0, sizeof t);
  t.tm_year = int(y) - 1900; t.tm_mon = int(mo) - 1; t.tm_mday = int(d); t.tm_hour = int(h); t.tm_min = int(mi); t.tm_sec = int(s);
  return uint64_t(timegm(&t));
}

static void testCalendarAgainstTimegm()
{
  unsigned seed = 12345;
  for (uint32_t y = 1970; y <= 2399; ++y) {
    for (unsigned m = 1; m <= 12; ++m) {
      const unsigned last = schedDaysInMonth(y, m);
      for (unsigned d : {1u, 15u, last}) {
        seed = seed * 1103515245u + 12345u;
        const unsigned h = (seed >> 8) % 24, mi = (seed >> 13) % 60, s = (seed >> 19) % 60;
        uint64_t utc = 0;
        const SchedCalendar c = cal(y, uint8_t(m), uint8_t(d), uint8_t(h), uint8_t(mi), uint8_t(s));
        CHECK(schedCalendarToUtc(c, &utc), "%u-%u-%u refused", y, m, d);
        CHECK(utc == hostUtc(y, m, d, h, mi, s), "%u-%02u-%02u %02u:%02u:%02u: %llu vs timegm %llu", y, m, d, h, mi, s,
              (unsigned long long)utc, (unsigned long long)hostUtc(y, m, d, h, mi, s));
      }
    }
  }
  CHECK(schedDaysInMonth(2000, 2) == 29 && schedDaysInMonth(2100, 2) == 28 && schedDaysInMonth(2028, 2) == 29 &&
        schedDaysInMonth(2027, 2) == 28, "leap rules");
}

static void testRanges()
{
  uint64_t utc = 0;
  CHECK(!schedCalendarToUtc(cal(1969, 12, 31, 23, 59, 59), &utc), "1969 accepted");
  CHECK(!schedCalendarToUtc(cal(2026, 0, 1, 0, 0, 0), &utc), "month 0 accepted");
  CHECK(!schedCalendarToUtc(cal(2026, 13, 1, 0, 0, 0), &utc), "month 13 accepted");
  CHECK(!schedCalendarToUtc(cal(2026, 1, 0, 0, 0, 0), &utc), "day 0 accepted");
  CHECK(!schedCalendarToUtc(cal(2026, 2, 29, 0, 0, 0), &utc), "2026-02-29 accepted");
  CHECK(schedCalendarToUtc(cal(2028, 2, 29, 0, 0, 0), &utc), "2028-02-29 refused");
  CHECK(!schedCalendarToUtc(cal(2026, 4, 31, 0, 0, 0), &utc), "04-31 accepted");
  CHECK(!schedCalendarToUtc(cal(2026, 1, 1, 24, 0, 0), &utc), "hour 24 accepted");
  CHECK(!schedCalendarToUtc(cal(2026, 1, 1, 0, 60, 0), &utc), "minute 60 accepted");
  CHECK(!schedCalendarToUtc(cal(2026, 1, 1, 0, 0, 60), &utc), "second 60 accepted");
  CHECK(!schedCalendarToUtc(cal(10000, 1, 1, 0, 0, 0), &utc), "year 10000 accepted");
}

static void testKeys()
{
  CHECK(schedKind("WakeByCalendarDate") == kSchedAutoWake, "autowake key");
  CHECK(schedKind("MaintenanceWakeCalendarDate") == kSchedMaintenance, "maintenance key");
  CHECK(schedKind("SleepServiceWakeCalendarKey") == kSchedSleepService, "sleepservice key");
  CHECK(schedKind("WakeRelativeToSleep") == kSchedRelative, "relative key");
  CHECK(schedKind("PowerByCalendarDate") == kSchedNone && schedKind("wake") == kSchedNone && schedKind(nullptr) == kSchedNone,
        "other keys");
  for (uint32_t k = 0; k <= 5; ++k) CHECK(std::strlen(schedKindName(k)) > 0, "name %u", k);
}

static void testDecode()
{
  // Maintenance 2026-11-30 03:00:00 UTC, the size IOPMrootDomain checks
  SchedCalendar c = cal(2026, 11, 30, 3, 0, 0, 1);
  SchedRequest r = schedDecode("MaintenanceWakeCalendarDate", &c, sizeof c, false, 0);
  CHECK(r.ok && r.kind == kSchedMaintenance && r.value == hostUtc(2026, 11, 30, 3, 0, 0), "maintenance decode %llu",
        (unsigned long long)r.value);
  r = schedDecode("SleepServiceWakeCalendarKey", &c, sizeof c, false, 0);
  CHECK(r.ok && r.kind == kSchedSleepService, "sleepservice decode");
  r = schedDecode("WakeByCalendarDate", &c, sizeof c, false, 0);
  CHECK(r.ok && r.kind == kSchedAutoWake, "autowake decode");
  // year 0: cleared
  SchedCalendar z = cal(0, 0, 0, 0, 0, 0);
  r = schedDecode("WakeByCalendarDate", &z, sizeof z, false, 0);
  CHECK(r.ok && r.value == 0, "year 0 not a clear");
  // wrong size / no data / a number for a calendar key
  r = schedDecode("MaintenanceWakeCalendarDate", &c, sizeof c - 1, false, 0);
  CHECK(!r.ok, "short calendar accepted");
  r = schedDecode("MaintenanceWakeCalendarDate", nullptr, 0, true, 120);
  CHECK(!r.ok, "a number for a calendar key accepted");
  // a field out of range: refused, nothing sent
  SchedCalendar bad = cal(2026, 13, 1, 0, 0, 0);
  r = schedDecode("MaintenanceWakeCalendarDate", &bad, sizeof bad, false, 0);
  CHECK(!r.ok && r.value == 0, "bad month accepted");
  // relative
  r = schedDecode("WakeRelativeToSleep", nullptr, 0, true, 120);
  CHECK(r.ok && r.kind == kSchedRelative && r.value == 120, "relative 120");
  r = schedDecode("WakeRelativeToSleep", nullptr, 0, true, 0);
  CHECK(r.ok && r.value == 0, "relative 0 not a clear");
  r = schedDecode("WakeRelativeToSleep", &c, sizeof c, false, 0);
  CHECK(!r.ok, "relative as data accepted");
  r = schedDecode("PowerByCalendarDate", &c, sizeof c, false, 0);
  CHECK(!r.ok && r.kind == kSchedNone, "power-on key accepted");
  CHECK(sizeof(SchedCalendar) == 12, "layout: %zu bytes", sizeof(SchedCalendar));
}

int main()
{
  testCalendarAgainstTimegm();
  testRanges();
  testKeys();
  testDecode();
  std::printf("sched_host: %d checks, %d failures\n", checks, failures);
  return failures ? 1 : 0;
}
