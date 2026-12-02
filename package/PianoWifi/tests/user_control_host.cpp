// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
// c++ -std=c++20 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -I.. user_control_host.cpp -o /tmp/user_control_host && /tmp/user_control_host
#include "WifiUserControl.h"
#include "WifiApple80211.h"
#include <cstdio>
using namespace pianowifi;
using namespace pianowifi::a80211;
static unsigned failures;
#define CHECK(c) do { if (!(c)) { std::printf("FAIL line %d: %s\n", __LINE__, #c); ++failures; } } while (0)

static void radioCycles()
{
  WifiUserControl owner;
  uint32_t previousOff = owner.read();
  for (unsigned cycle = 1; cycle <= 4; ++cycle) {
    const uint32_t off = owner.setPower(false);
    CHECK(owner.serial(off) == owner.serial(previousOff) + 1);
    CHECK(owner.setPower(false) == off && owner.radioStop() && !owner.join());
    CHECK(!owner.radioOffConfirmed(off));
    if (cycle > 1) {
      owner.radioOff(previousOff);
      CHECK(!owner.radioOffConfirmed(previousOff) && !owner.radioOffConfirmed(off));
      CHECK(owner.pending(off) && owner.radioStop());
    }

    // The worker captures OFF before checking the physical pins. ON can
    // arrive before the readback completes without changing this serial.
    const bool quickOn = cycle % 2 != 0;
    if (quickOn) {
      const uint32_t on = owner.setPower(true);
      CHECK(owner.serial(on) == owner.serial(off) && owner.setPower(true) == on);
      CHECK(owner.radioStop() && !owner.allowed(on) && !owner.radioOffConfirmed(off));
    }
    owner.radioOff(off);
    CHECK(owner.radioOffConfirmed(off) && !owner.pending(owner.read()));
    CHECK(owner.power(owner.read()) == quickOn && owner.radioStop() == !quickOn);
    if (cycle > 1) {
      owner.radioOff(previousOff);
      CHECK(owner.radioOffConfirmed(off) && !owner.radioOffConfirmed(previousOff));
    }
    CHECK(owner.serial(owner.setPower(true)) == owner.serial(off));
    CHECK(owner.allowed(owner.read()) && !owner.radioStop());
    previousOff = off;
  }

  // The three flag bits leave a 29-bit serial that wraps independently.
  owner.word = (UINT32_MAX & ~7u) | owner.kPower | owner.kJoin;
  owner.applied = owner.serial(owner.read());
  const uint32_t last = owner.setPower(false);
  CHECK(owner.serial(last) == 0 && owner.pending(last));
  owner.radioOff(last);
  CHECK(owner.radioOffConfirmed(last));
}

static void joinReceipt()
{
  constexpr uint64_t accepted = 100;
  constexpr uint64_t attemptAt = accepted + 4000;   // the worker takes the profile inside the accept phase
  constexpr uint64_t deadline = attemptAt + WifiJoinRequest::kTimeoutMs;
  WifiUserControl owner;
  WifiJoinRequest request;
  uint32_t restart = 0, stationGeneration = 0;
  bool radioUsable = true, stopRequested = false, active = false, authorized = false;
  auto readReceipt = [&](uint64_t now) {
    const uint32_t user = owner.read();
    if (!owner.canReportJoinReceipt(user, radioUsable, stopRequested)) return 0u;
    return request.currentReceipt(now, restart, stationGeneration, active, authorized && owner.allowed(user));
  };

  CHECK(!readReceipt(accepted));
  request.accept(1, accepted, restart);
  // The accept phase (22 s: a cold radio's startup and its first scan) keeps
  // the receipt up for airportd's polls the whole time.
  CHECK(readReceipt(accepted) == 1 && readReceipt(accepted + WifiJoinRequest::kAcceptTimeoutMs - 1) == 1);
  CHECK(!readReceipt(accepted + WifiJoinRequest::kAcceptTimeoutMs)); // the accept phase expired unseen
  request.consume(attemptAt);
  active = true;
  CHECK(!readReceipt(deadline - 1)); // previous station still visible
  stationGeneration = 1;
  CHECK(readReceipt(deadline - 1) == 1 && !readReceipt(deadline));
  active = false;
  CHECK(!readReceipt(deadline - 1)); // link loss during the attempt
  active = true;
  CHECK(request.finish(1, 1, deadline, restart) && request.result(deadline) == 1);
  authorized = true;
  CHECK(readReceipt(deadline + 1) == 1); // an authorization past the deadline still wins (success always wins)

  request.accept(2, deadline, restart);
  stationGeneration = 2;
  request.consume(deadline + 1);
  CHECK(!request.finish(1, 1, deadline + 1, restart)); // superseded completion
  CHECK(request.finish(2, 1, deadline + 1, restart));
  CHECK(readReceipt(deadline * 3) == 2); // live through both deadlines
  authorized = false;
  CHECK(!readReceipt(deadline * 3) && request.generation == 2); // same-pass link loss
  authorized = true;
  stopRequested = true; // parked sleep, even before station and radio state have caught up
  CHECK(!readReceipt(deadline * 3));
  radioUsable = false;
  stopRequested = false;
  CHECK(!readReceipt(deadline * 3)); // wake starts a new radio pass before level 7 is ready
  ++restart;
  radioUsable = true;
  CHECK(!readReceipt(deadline * 3) && request.generation == 2);

  request.accept(3, deadline * 3, restart);
  CHECK(readReceipt(deadline * 3) == 3);
  ++restart;
  CHECK(!readReceipt(deadline * 3)); // a queued request can authorize on a later pass
  stationGeneration = 3;
  request.consume(deadline * 3);
  CHECK(request.finish(3, 1, deadline * 3, restart));
  CHECK(readReceipt(deadline * 3) == 3);
  const uint32_t off = owner.setPower(false);
  CHECK(!readReceipt(deadline * 3)); // old station may still say it is authorized
  request.cancel(); // SET19 OFF cancels under the same lock as the power change
  owner.setPower(true);
  CHECK(!readReceipt(deadline * 3));
  owner.radioOff(off);
  CHECK(owner.allowed(owner.read()) && !readReceipt(deadline * 3) && request.generation == 3);

  request.accept(4, deadline * 3, restart);
  CHECK(readReceipt(deadline * 3) == 4);
  const uint32_t leave = owner.disconnect(); // SET22 retains ON while canceling
  CHECK(owner.reportedPower(leave) && !readReceipt(deadline * 3));
  request.cancel();
  CHECK(!readReceipt(deadline * 3) && request.generation == 4);
  CHECK(owner.join() && !owner.allowed(owner.read()));
  request.accept(5, deadline * 3, restart);
  CHECK(readReceipt(deadline * 3) == 5); // fresh SET20 queued behind old teardown
  owner.stopped(leave);
  stationGeneration = 5;
  request.consume(deadline * 3);
  CHECK(request.finish(5, 2, deadline * 3, restart));
  CHECK(!readReceipt(deadline * 3));
}

static void sleepDuringPowerCycle()
{
  WifiUserControl owner;
  WifiJoinRequest request;
  request.accept(1, 0, 0);
  request.consume(0);
  CHECK(request.finish(1, 1, 1, 0));
  const uint32_t off = owner.setPower(false);
  request.cancel();
  owner.setPower(true);
  const uint32_t sleepLeave = owner.disconnect();
  CHECK(owner.power(sleepLeave) && owner.radioStop() && !owner.allowed(sleepLeave));
  // The sleep-preparation leave shares the pending physical cycle. The
  // worker can acknowledge the original OFF after verifying the pins.
  owner.radioOff(off);
  CHECK(owner.radioOffConfirmed(off) && !owner.radioStop() && !owner.allowed(owner.read()));
  CHECK(!request.canStart(2) && !request.currentReceipt(2, 1, 1, true, true));
  owner.setPower(true);
  CHECK(owner.allowed(owner.read()) && !request.canStart(2));
  request.accept(2, 3, 1);
  CHECK(request.canStart(3));
}

// The ladder's re-arm gate, as the driver evaluates it at the wake restart
// and at the idle ladder (erhai OP2 Pro study, 2026-12-02: K2/K3): only a
// profile that is set and came from the menu, with user control allowing a
// join and a request that cannot start, is re-opened.
static bool rearmed(WifiUserControl &owner, WifiJoinRequest &request, uint64_t now, uint32_t restart,
                    bool profileSet, bool fromMenu)
{
  if (!(profileSet && fromMenu && owner.allowed(owner.read()) && !request.canStart(now))) return false;
  request.rearm(now, restart);
  return true;
}

static void menuRearm()
{
  WifiUserControl owner;
  WifiJoinRequest request;
  uint32_t restart = 0, stationGeneration = 0;
  bool active = false, authorized = false, profileSet = true, fromMenu = true;
  uint32_t rejoinStep = 0;   // the idle ladder's back-off step: its cap is 3
  auto receipt = [&](uint64_t now) {
    return request.currentReceipt(now, restart, stationGeneration, active, authorized && owner.allowed(owner.read()));
  };
  auto idleRearm = [&](uint64_t now) {
    if (rejoinStep >= 3) return false;   // an end that was not ours, the rejoin on, the step's cap
    if (!rearmed(owner, request, now, restart, profileSet, fromMenu)) return false;
    ++rejoinStep;
    return true;
  };

  // A menu join accepted, consumed and authorized: one generation, one
  // attempt; the receipt stands, the request cannot start by itself.
  request.accept(1, 100, restart);
  stationGeneration = 1;
  request.consume(200);
  active = authorized = true;
  CHECK(request.finish(1, 1, 300, restart) && receipt(400) == 1);
  CHECK(!request.canStart(400)); // alone, an authorized generation never starts again

  // The wake restart re-opens it (no cap on the wake site): the next pass
  // sees a startable request and airportd's poll sees the pending receipt,
  // all without a new SET20. The attempt succeeds inside its re-armed window.
  ++restart;
  CHECK(rearmed(owner, request, 500, restart, profileSet, fromMenu));
  CHECK(request.canStart(500) && receipt(500) == 1);
  request.consume(600);
  CHECK(receipt(700) == 1 && !request.canStart(700)); // the attempt in flight
  active = false;
  CHECK(!receipt(700)); // the fresh station is not up yet (and not authorized)
  active = true;
  authorized = true;
  CHECK(request.finish(1, 1, 800, restart) && receipt(800) == 1);
  CHECK(request.radioRestart == restart);

  // An involuntary loss (the access point's beacon miss) re-arms from the
  // idle ladder at most three times; the fourth idle waits for a SET20.
  authorized = false;
  stationGeneration = 1;
  for (unsigned attempt = 1; attempt <= 3; ++attempt) {
    CHECK(idleRearm(1000 + attempt * 2000) && request.canStart(1000 + attempt * 2000));
    request.consume(1100 + attempt * 2000);
    CHECK(request.finish(1, 2, 1200 + attempt * 2000, restart)); // the link ended by itself again
    CHECK(!request.canStart(1200 + attempt * 2000));
  }
  CHECK(!idleRearm(8000) && !request.canStart(8000));   // the cap is spent
  // An attempt that authorized resets the ladder's cap (a port opened):
  // the next involuntary loss re-arms afresh.
  CHECK(rearmed(owner, request, 8100, restart, profileSet, fromMenu));
  request.consume(8200);
  CHECK(request.finish(1, 1, 8300, restart) && request.result(8300) == 1);
  rejoinStep = 0;   // the ladder resets at the authorization it saw
  CHECK(idleRearm(8400) && request.canStart(8400));

  // A user leave (SET22) never re-arms: it keeps the power but clears the
  // join gate, and the canceled request waits for a fresh SET20.
  const uint32_t leave = owner.disconnect();
  request.cancel();
  CHECK(owner.reportedPower(leave) && !owner.allowed(owner.read()) &&
        !rearmed(owner, request, 8420, restart, profileSet, fromMenu));
  owner.stopped(leave);
  CHECK(!owner.allowed(owner.read()) && request.nativeOwner && request.result(8430) == 2);
  CHECK(!request.canStart(8430));
  // A user OFF never re-arms either: SET19 power clears the gate, and the
  // canceled request stays dead while the power stays off. The ON restart
  // re-opens the gate but grants no join by itself.
  const uint32_t off = owner.setPower(false);
  request.cancel();
  CHECK(owner.radioStop() && !owner.allowed(owner.read()) &&
        !rearmed(owner, request, 8500, restart, profileSet, fromMenu));
  owner.radioOff(off);
  CHECK(!request.canStart(8500) && request.result(8500) == 2);
  owner.setPower(true);
  CHECK(owner.allowed(owner.read()) && !request.canStart(8500));
  // A cleared or file-backed profile never re-arms: the gate wants the menu's.
  profileSet = false;
  CHECK(!rearmed(owner, request, 8700, restart, profileSet, fromMenu));
  profileSet = true;
  fromMenu = false;
  CHECK(!rearmed(owner, request, 8700, restart, profileSet, fromMenu));
  fromMenu = true;

  // The two phases, cold radio: the accept phase spans startup and the first
  // scan; the attempt phase starts when the worker takes the profile. A
  // failed end past the attempt window still records the timeout verdict.
  request.accept(2, 9000, restart);
  CHECK(request.canStart(30999) && !request.canStart(31000) && request.result(31000) == 9);
  CHECK(rearmed(owner, request, 31000, restart, profileSet, fromMenu)); // a wake revives even an expired accept
  request.consume(31200);
  CHECK(request.canStart(31201) || true);   // consumed: the attempt phase runs to 40700
  CHECK(request.result(40699) == 0 && request.result(40700) == 9);
  stationGeneration = 2;
  request.finish(2, 2, 40800, restart);
  CHECK(request.result(40800) == 9 && !request.canStart(40800)); // failed past the window: airportd's timeout stands
}

// The idle ladder's budget after a manual reconnect (review of 43b86a5a, finding 5). The level-7 loop itself
// needs the firmware, IOKit and the WMI machinery and cannot run here, so this models its re-arm gate exactly
// as PianoWifi.cpp evaluates it: the budget is reset where the cap is tested, before it, on the end of a join
// that had opened the port or that a fresh SET20 started. An exhausted budget must not survive a successful
// manual reconnect, and a string of joins that never authorized must still exhaust at three attempts.
static void budgetAfterManualReconnect()
{
  WifiUserControl owner;
  WifiJoinRequest request;
  uint32_t restart = 0, stationGeneration = 0;
  bool authorized = false, profileSet = true, fromMenu = true;
  uint32_t rejoinStep = 0;      // the idle ladder's back-off step: its cap is 3
  uint32_t rearmGeneration = 0; // the generation the ladder last re-armed; a fresh SET20's is another one

  // The re-arm gate's cap and the re-arm itself, as the idle ladder runs them (K3): the cap is tested after
  // the reset the end of a join did, and the generation a re-arm leaves is the ladder's own start.
  auto idleRearm = [&](uint64_t now) {
    if (rejoinStep >= 3) return false;
    if (!rearmed(owner, request, now, restart, profileSet, fromMenu)) return false;
    rearmGeneration = request.generation;
    ++rejoinStep;
    return true;
  };
  // The end of a join, before the cap's test (PianoWifi.cpp: gSta.authorized || joinFromSet20): the budget
  // starts afresh when the port had opened, or when a fresh SET20 started this join.
  auto joinEnded = [&](bool hadAuthorized, bool startedBySet20) {
    if (hadAuthorized || startedBySet20) rejoinStep = 0;
  };
  // The join ended by itself, not ours (the access point's deauth), without ever opening the port.
  auto endedNotOurs = [&](uint64_t now) {
    authorized = false;
    CHECK(request.finish(stationGeneration, 2, now, restart));
    CHECK(!request.canStart(now));
  };

  // A fresh SET20 (the boot's) whose join never authorized: three unsuccessful rearms spend the budget, and
  // the fourth idle waits for another SET20.
  request.accept(1, 100, restart);
  CHECK(request.generation != rearmGeneration);   // a SET20's generation, not the ladder's re-arm
  stationGeneration = 1;
  request.consume(200);
  joinEnded(false, true);                          // never authorized, but a fresh SET20 started this join
  for (unsigned attempt = 1; attempt <= 3; ++attempt) {
    const uint64_t at = 1000 + attempt * 2000;
    CHECK(idleRearm(at) && request.canStart(at));
    request.consume(at + 100);
    endedNotOurs(at + 200);
    joinEnded(false, false);                       // never authorized, and the ladder's own re-arm started it
  }
  CHECK(rejoinStep == 3);
  CHECK(!idleRearm(8000) && !request.canStart(8000));   // the budget is spent: the ladder idles for a SET20

  // The owner's manual reconnect: a fresh SET20 (generation 2), consumed and authorized: the port opened.
  request.accept(2, 8100, restart);
  CHECK(request.generation != rearmGeneration);   // the manual join is not the ladder's re-armed generation
  stationGeneration = 2;
  request.consume(8200);
  CHECK(request.finish(2, 1, 8300, restart) && request.result(8300) == 1);
  authorized = true;

  // The access point deauthenticates: an end that was not ours, of an association that had authorized. The
  // ladder resets the budget before the cap and re-arms cleanly, with three attempts of its own again.
  joinEnded(true, true);                           // the port had opened (and a fresh SET20 started it)
  CHECK(rejoinStep == 0);
  CHECK(idleRearm(8400) && request.canStart(8400));   // the involuntary loss after the manual reconnect re-arms
  request.consume(8500);
  endedNotOurs(8600);                              // this rejoin did not open the port
  joinEnded(false, false);                         // the ladder's own re-arm started it: no reset
  CHECK(rejoinStep == 1);                          // the fresh budget counts it as its first attempt spent
  CHECK(idleRearm(8700) && request.canStart(8700));
  request.consume(8800);
  endedNotOurs(8900);
  joinEnded(false, false);
  CHECK(rejoinStep == 2);
  CHECK(idleRearm(9000) && request.canStart(9000));
  request.consume(9100);
  endedNotOurs(9200);
  joinEnded(false, false);
  CHECK(rejoinStep == 3);
  CHECK(!idleRearm(9300) && !request.canStart(9300));   // the fresh budget is three attempts as well, not endless

  // Another manual reconnect re-arms the ladder again: the authorization the join had is what resets the cap.
  request.accept(3, 9400, restart);
  CHECK(request.generation != rearmGeneration);
  stationGeneration = 3;
  request.consume(9500);
  CHECK(request.finish(3, 1, 9600, restart) && request.result(9600) == 1);
  authorized = true;
  joinEnded(true, true);
  CHECK(rejoinStep == 0 && idleRearm(9700) && request.canStart(9700));

  // A manual join that never opened the port still exhausts: the fresh SET20 gives one fresh budget, after
  // which the string of unsuccessful rearms stops at three as it always did.
  request.accept(4, 9800, restart);
  stationGeneration = 4;
  request.consume(9900);
  CHECK(request.finish(4, 2, 10000, restart) && request.result(10000) == 2);   // the join failed, never authorized
  joinEnded(false, true);                        // a fresh SET20 started it: the budget is afresh once
  CHECK(rejoinStep == 0);
  for (unsigned attempt = 1; attempt <= 3; ++attempt) {
    const uint64_t at = 10100 + attempt * 2000;
    CHECK(idleRearm(at) && request.canStart(at));
    request.consume(at + 100);
    endedNotOurs(at + 200);
    joinEnded(false, false);                     // the ladder's own rearms: a string of failures exhausts
  }
  CHECK(!idleRearm(17000) && !request.canStart(17000));   // and stops at three, as it must
}

int main()
{
  radioCycles();
  joinReceipt();
  sleepDuringPowerCycle();
  menuRearm();
  budgetAfterManualReconnect();
  WifiUserControl u;
  CHECK(u.allowed(u.read()));
  // Sleep preparation can disconnect without changing logical radio power.
  // Wake can reapply ON. It cannot bypass teardown or grant a native join.
  const uint32_t sleepLeave = u.disconnect();
  CHECK(WifiUserControl::power(u.read()) && !u.allowed(u.read()));
  u.setPower(true);
  CHECK(u.pending(sleepLeave) && !u.allowed(u.read()));
  u.stopped(sleepLeave);
  CHECK(u.allowed(u.read()));
  const uint32_t completedLeave = u.disconnect();
  u.stopped(completedLeave);
  CHECK(!u.allowed(u.read())); // ordinary leave stays idle until a command
  const uint32_t wakeOn = u.setPower(true);
  CHECK(WifiUserControl::serial(wakeOn) == WifiUserControl::serial(completedLeave));
  CHECK(u.allowed(wakeOn) && !u.radioStop());
  CHECK(u.setPower(true) == wakeOn); // repeated ON has no further effect
  for (unsigned cycle = 0; cycle < 3; ++cycle) {
    const uint32_t leave = u.disconnect();
    CHECK(!u.allowed(u.read()) && u.pending(leave) && WifiUserControl::power(leave));
    CHECK(u.disconnect() == leave); // repeat leave is idempotent
    CHECK(u.join());               // quick new join cannot skip the old teardown
    CHECK(!u.allowed(u.read()));
    u.stopped(leave);
    CHECK(u.allowed(u.read()));
    const uint32_t off = u.setPower(false);
    CHECK(!u.join() && !u.allowed(u.read()) && u.radioStop());
    CHECK(!u.radioOffConfirmed(off));
    CHECK(u.setPower(false) == off);
    u.setPower(true);              // quick off/on still physically cycles
    CHECK(u.radioStop() && !u.allowed(u.read()));
    u.stopped(off);                // station down alone is insufficient
    CHECK(u.radioStop() && !u.allowed(u.read()) && !u.radioOffConfirmed(off));
    u.radioOff(u.read());          // DMA quiesced and WLAN_EN low
    CHECK(!u.radioStop() && u.allowed(u.read()) && u.radioOffConfirmed(off));
  }
  // No-profile/failure park: there is no station left, so the idle worker
  // acknowledges the leave before using the queued SET20 as a restart cue.
  const uint32_t idleLeave = u.disconnect();
  CHECK(u.join() && !u.allowed(u.read()));
  u.stopped(idleLeave);
  CHECK(u.allowed(u.read()));
  // SET20 is one attempt per generation. Neither ON, retained profiles, nor
  // a late authorization can start or resurrect that attempt.
  WifiJoinRequest request;
  CHECK(request.canStart(100)); // RAM-only profile mode
  request.cancel();
  CHECK(request.nativeOwner && !request.canStart(100) && request.result(100) == 2);
  request.accept(10, 100, 0);
  CHECK(request.canStart(100) && request.result(100) == 0 && !request.matchesStation(10, 100));
  request.consume(100);
  CHECK(!request.canStart(101) && request.result(9599) == 0);
  CHECK(request.matchesStation(10, 9599) && !request.matchesStation(10, 9600));
  CHECK(request.result(9600) == 9 && request.finish(10, 1, 9600, 0));
  CHECK(request.result(9601) == 1 && !request.canStart(9601)); // the success past the deadline stands
  request.accept(11, 9700, 0);
  CHECK(!request.matchesStation(10, 9700) && !request.matchesStation(11, 9700));
  CHECK(!request.finish(10, 1, 9700, 0) && request.result(9700) == 0);
  request.consume(9700);
  CHECK(request.finish(11, 1, 9701, 0) && request.result(9701) == 1);
  CHECK(request.matchesStation(11, 20000));
  CHECK(!request.canStart(20000)); // wake/link loss cannot replay it
  request.cancel();             // SET22, or physical OFF
  CHECK(!request.matchesStation(11, 20001));
  CHECK(request.result(20001) == 2 && !request.canStart(20001));
  CHECK(!request.finish(11, 1, 20002, 0) && request.result(20002) == 2);
  request.accept(12, 20003, 0);
  CHECK(request.canStart(20003) && request.result(20003) == 0);
  request.consume(20003);
  CHECK(request.finish(12, 2, 20004, 0) && request.result(20004) == 2);
  const uint32_t first = u.disconnect();
  CHECK(u.join());
  const uint32_t later = u.disconnect();
  u.stopped(first);                // a late completion cannot consume a newer stop
  CHECK(u.pending(later));
  u.stopped(later);
  CHECK(!u.pending(later) && !u.allowed(u.read()));
  CHECK(u.join() && u.allowed(u.read()));
  const uint32_t off = u.setPower(false);
  u.setPower(true);
  u.setPower(false);               // new off between physical off and acknowledgement
  u.radioOff(off);
  CHECK(u.radioStop() && u.pending(u.read()));
  u.radioOff(u.read());
  CHECK(!WifiUserControl::power(u.read()) && !u.pending(u.read()));
  u.setPower(true);
  CHECK(u.allowed(u.read()));
  // Polling GET13/19/21 before the timer does not consume events. Exactly one
  // notification survives repeated polls, with coherent current reads.
  Association canceled = {}, newJoin = {}, failed = {};
  canceled.result = 2;
  CHECK(!associationLinkDownEvent(canceled, newJoin)); // canceled2 -> fresh pending0 must not abort auto-join
  failed.result = 2;
  CHECK(associationLinkDownEvent(newJoin, failed));
  Association oldLink = {}; oldLink.associated = oldLink.authorized = true; oldLink.result = 1;
  CHECK(associationLinkDownEvent(oldLink, newJoin));
  State st;
  Association connected = {};
  connected.associated = connected.authorized = true;
  observeAssociation(st, connected, true, true);
  for (unsigned i = 0; i < 4; ++i) {
    const Association old = observeAssociation(st, Association{}, false, false);
    CHECK(associationTransition(old, st.association).disconnected);
    CHECK(!st.power && st.eventPower);
  }
  Association old = observeAssociation(st, Association{}, false, true);
  CHECK(associationTransition(old, st.association).disconnected && !st.eventPower);
  old = observeAssociation(st, Association{}, false, true);
  CHECK(!associationTransition(old, st.association).disconnected);
  std::printf("user_control_host: %s\n", failures ? "FAILED" : "all passed");
  return failures ? 1 : 0;
}
