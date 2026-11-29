// SPDX-License-Identifier: BSD-2-Clause-Patent
// Build: c++ -std=c++20 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -I.. deaf_join_host.cpp -o /tmp/deaf_join_host && /tmp/deaf_join_host
// PianoWifiDeafJoinV1: the restart decision after a deaf association and the end history (WifiDeafJoin.h). The sequences
// replay the shape of the saved consoles of 2026-11-18..25 (a beacon miss after minutes of traffic, then joins that
// associate, hear nothing and end by the next beacon miss 6-8 s later) without any network identity.
#include "WifiDeafJoin.h"
#include <cassert>
#include <cstdio>
#include <cstring>

using namespace pianowifi;

namespace {

DeafJoinInput deaf(uint32_t mode, uint64_t now, uint64_t last = 0)
{
  DeafJoinInput in;
  in.mode = mode;
  in.associated = true;
  in.authorized = false;
  in.rxDuring = 0;
  in.upMs = 7880;
  in.beaconMiss = true;
  in.notOurs = true;
  in.nowMs = now;
  in.lastRestartMs = last;
  return in;
}

DeafJoinInput healthyLoss(uint32_t mode, uint64_t now)
{
  DeafJoinInput in = deaf(mode, now);
  in.authorized = true;
  in.rxDuring = 173863;
  in.upMs = 307622;
  return in;
}

void testModes()
{
  // mode 0: never anything (the installed behaviour)
  assert(deafJoinVerdict(deaf(0, 400000)) == kDeafNone);
  assert(deafJoinVerdict(healthyLoss(0, 400000)) == kDeafNone);
  // mode 1: the deaf join restarts; a loss after a healthy association does not
  assert(deafJoinVerdict(deaf(1, 400000)) == kDeafHeardNothing);
  assert(deafJoinVerdict(healthyLoss(1, 400000)) == kDeafNone);
  // mode 2: also the healthy association's beacon miss
  assert(deafJoinVerdict(deaf(2, 400000)) == kDeafHeardNothing);
  assert(deafJoinVerdict(healthyLoss(2, 400000)) == kDeafBeaconMiss);
  // a deauthentication after a healthy association: mode 2 only restarts on a beacon miss
  DeafJoinInput d = healthyLoss(2, 400000);
  d.beaconMiss = false;
  assert(deafJoinVerdict(d) == kDeafNone);
  // an unknown mode is off
  assert(deafJoinVerdict(deaf(3, 400000)) == kDeafNone);
  assert(deafJoinVerdict(deaf(0xffffffffu, 400000)) == kDeafNone);
}

void testNotOurs()
{
  // a user stop/leave, the drop test's own leave, a suspend or a shutdown never restarts
  DeafJoinInput in = deaf(2, 400000);
  in.notOurs = false;
  assert(deafJoinVerdict(in) == kDeafNone);
  in = deaf(2, 400000);
  in.stopRequested = true;
  assert(deafJoinVerdict(in) == kDeafNone);
  // a join that never associated (the access point gone: no answer) is the scan's business, not a restart's
  in = deaf(2, 400000);
  in.associated = false;
  assert(deafJoinVerdict(in) == kDeafNone);
  // the SET20 deadline (9.5 s) on an associated, silent join counts (cryptex1-ctl2's 2.4 GHz candidate: result 9)
  in = deaf(1, 400000);
  in.beaconMiss = false;
  in.upMs = 6254;
  assert(deafJoinVerdict(in) == kDeafHeardNothing);
  // a request replaced right after the association (airportd's next SET20 within ms): too short to call it deaf
  in = deaf(1, 400000);
  in.beaconMiss = false;
  in.upMs = 120;
  assert(deafJoinVerdict(in) == kDeafNone);
  in.upMs = kDeafMinUpMs - 1;
  assert(deafJoinVerdict(in) == kDeafNone);
  in.upMs = kDeafMinUpMs;
  assert(deafJoinVerdict(in) == kDeafHeardNothing);
  // one received entry (EAPOL message 1, a broadcast) is not deaf: the four-way handshake's own failure is not ours to fix
  in = deaf(1, 400000);
  in.rxDuring = 1;
  assert(deafJoinVerdict(in) == kDeafNone);
  // an open network: authorized at once, no data yet, ended by a beacon miss: mode 1 keeps the old behaviour
  in = deaf(1, 400000);
  in.authorized = true;
  assert(deafJoinVerdict(in) == kDeafNone);
}

void testRateLimit()
{
  const uint64_t t0 = 400000;
  assert(deafJoinVerdict(deaf(1, t0, 0)) == kDeafHeardNothing);
  // the next deaf join after the restart, too soon: the old behaviour, reported as limited
  assert(deafJoinVerdict(deaf(1, t0 + 30000, t0)) == kDeafRateLimited);
  assert(deafJoinVerdict(deaf(1, t0 + kDeafRestartMinGapMs - 1, t0)) == kDeafRateLimited);
  assert(deafJoinVerdict(deaf(1, t0 + kDeafRestartMinGapMs, t0)) == kDeafHeardNothing);
  // a clock that went backwards (should not happen) does not block forever
  assert(deafJoinVerdict(deaf(1, t0 - 1, t0)) == kDeafHeardNothing);
  // nothing wanted: never "limited"
  assert(deafJoinVerdict(healthyLoss(1, t0 + 1000)) == kDeafNone);
}

// The 11-25 sequence: a healthy association lost by a beacon miss, one join with no answer, then deaf joins every ~9.5 s.
// mode 0: 16 deaf joins and no restart (the console); mode 1: one restart after the first deaf join; mode 2: the restart
// follows the first beacon miss.
uint32_t replay(uint32_t mode, EndHistory &h)
{
  uint64_t now = 374976, last = 0;
  uint32_t restarts = 0;
  auto end = [&](const DeafJoinInput &in, uint8_t kind) {
    const uint32_t v = deafJoinVerdict(in);
    EndRecord r;
    r.atS = uint32_t(in.nowMs / 1000);
    r.upMs = in.associated ? in.upMs : 0;
    r.rx = in.rxDuring;
    r.kind = kind;
    r.verdict = uint8_t(v);
    r.channel = 40;
    r.authorized = in.authorized;
    r.generation = uint16_t(h.total + 1);
    h.add(r);
    if (v == kDeafHeardNothing || v == kDeafBeaconMiss) {
      ++restarts;
      last = in.nowMs;
      return true;
    }
    return false;
  };
  if (end(healthyLoss(mode, now), kEndBeaconMiss)) return restarts;   // mode 2: the firmware restarts here (cured)
  now += 3000;
  DeafJoinInput none = deaf(mode, now, last);
  none.associated = false;
  none.beaconMiss = false;
  end(none, kEndNoAnswer);
  for (int join = 0; join < 16; ++join) {
    now += 9500;
    if (end(deaf(mode, now, last), kEndBeaconMiss)) return restarts;   // mode 1: restart; the fresh firmware hears again
  }
  return restarts;
}

void testReplay()
{
  EndHistory h0, h1, h2;
  assert(replay(0, h0) == 0);
  assert(h0.total == 18 && h0.byKind[kEndBeaconMiss] == 17 && h0.byKind[kEndNoAnswer] == 1);
  assert(h0.deafJoins == 16 && h0.restarts == 0);
  assert(replay(1, h1) == 1);
  assert(h1.total == 3 && h1.deafJoins == 1 && h1.restarts == 1);
  assert(replay(2, h2) == 1);
  assert(h2.total == 1 && h2.deafJoins == 0 && h2.restarts == 1);
}

void testFormat()
{
  EndHistory h;
  char line[1024];
  size_t n = h.format(line, sizeof line, 0);
  assert(n == strlen(line));
  assert(strstr(line, "PianoWifiEndsV1 mode 0 ends 0 ours 0 deauth 0") == line);
  assert(!strchr(line, ';'));
  replay(1, h);
  h.kickoutsKept = 2;
  h.lastKickoutReason = 1;
  n = h.format(line, sizeof line, 1);
  assert(n == strlen(line) && n < sizeof line);
  assert(strstr(line, "ends 3 "));
  assert(strstr(line, "bmiss 2 "));
  assert(strstr(line, "noassoc 1 "));
  assert(strstr(line, "deaf 1 restarts 1 limited 0 kickouts-kept 2 last-kickout-reason 1"));
  assert(strstr(line, "; t 374 bmiss reason 0 up 307622 rx 173863 ch 40 auth gen 1"));
  assert(strstr(line, "noauth gen 3 heard nothing"));
  // the ring keeps the last kEndRecords, oldest first
  EndHistory r;
  for (uint32_t i = 0; i < 20; ++i) {
    EndRecord e;
    e.atS = 100 + i;
    e.kind = kEndDeauth;
    e.reason = 6;
    r.add(e);
  }
  n = r.format(line, sizeof line, 2);
  assert(r.total == 20 && r.byKind[kEndDeauth] == 20);
  const char *first = strstr(line, "; t ");
  assert(first && strncmp(first, "; t 112 ", 8) == 0);
  assert(strstr(line, "; t 119 deauth reason 6"));
  assert(!strstr(line, "; t 111 "));
  // a short buffer: truncated, NUL-terminated, never past capacity
  char small[40];
  memset(small, 'x', sizeof small);
  n = r.format(small, sizeof small, 2);
  assert(n == sizeof small - 1 && small[sizeof small - 1] == 0);
  char one[1] = {'x'};
  assert(r.format(one, 1, 2) == 0 && one[0] == 0);
  assert(r.format(nullptr, 0, 2) == 0);
  // no address-like text can appear: only digits, letters and the separators of the format
  for (const char *p = line; *p; ++p) assert(*p != ':');
}

}  // namespace

int main()
{
  testModes();
  testNotOurs();
  testRateLimit();
  testReplay();
  testFormat();
  printf("deaf_join_host: all checks passed\n");
  return 0;
}
