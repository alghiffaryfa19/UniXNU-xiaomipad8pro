// SPDX-License-Identifier: BSD-2-Clause-Patent
// UniXNU-piano 2026-11-29 (ufs-ahit): RootRecover.h against the model (UfsModel.h) with the production command, queue and power code:
// the live auto-hibernate switch (on: snapshot, armed, the idle rule; off: a hibernated link brought out before any doorbell), the
// controller's own Hibern8 transitions counted, and error injection proving the root disk survives: an IS.UE during the controller's
// Hibern8 exit (link tier: doorbells cleared, Hibern8 exit, NOP, requeue), the same with the exit failing (host reset: HCE, vendor
// registers and UniPro attributes back, link start-up, power mode, request list, device init, unit attention, requeue), a link lost,
// a command timeout, two commands in flight, a fatal status found before a command, the one-slot host, a wake whose exits fail; the
// bounded failures (a device that never answers; a command that fails after every recovery; mode 1 without a link-tier case) end in
// the quarantine as before, never in a hang; the stop rule turning auto-hibernate off; a suspect event that heals by itself, and the
// misread rule falling back to counting; mode 0 and auto-hibernate never on: byte for byte the old path.
#include "UfsModel.h"
#include "../CpuQos.h"

static std::array<uint8_t, 131072> out;
static bool has (const char *needle) { return linesContain (needle); }

// The model's UIC error code registers clear when read, as the controller's do.
static uint64_t ioRecover (unsigned op, uint64_t address, uint64_t value, void *bytes)
{
  if (op == 0 && address >= 0x38 && address <= 0x48) {
    const uint32_t v = reg (unsigned (address));
    reg (unsigned (address)) = 0;
    return v;
  }
  return io (op, address, value, bytes);
}

static void start (Fault f = Fault::None, unsigned left = 1, uint32_t mode = kRecoverReset)
{
  reset (f);
  m.faultLeft = left;
  callback = ioRecover;
  gRecover.mode = mode;
}

static void readOk (uint64_t lba = 3)
{
  out.fill (0);
  const uint32_t status = hostRead4k (0, lba, 1, out.data ());
  if (status) { for (auto &l : gPowerLines) printf ("  | %s\n", l.c_str ()); }
  assert (status == 0 && out[0] == uint8_t (0x7b + m.lastSlot) && out[4095] == out[0]);
}
static void assertHealthy (uint32_t ahit)
{
  assert (!gHost.poisoned && gHost.ready && reg (0x18) == ahit && !gRecover.running && !gRecover.closed && gRecover.issuing == 0);
  assert (!gPanicSlotBusy && gPanics == 0);
  assert (std::find (m.events.begin (), m.events.end (), "ua-on-data") == m.events.end ());
  readOk ();
}

static void defaults ()
{
  // Mode 2 (the default) but auto-hibernate never on: not armed; a timeout quarantines exactly as before, nothing is reset.
  start (Fault::Stuck, 1, kRecoverReset);
  assert (!hostRecoverArmed ());
  assert (hostRead4k (0, 3, 1, out.data ()) == kIOReturnTimeout);
  assert (m.resets == 0 && m.clears == 0 && gRecover.recoveries == 0 && gPowerLines.empty ());
  assertQuarantined ();
  // Mode 0 with auto-hibernate on: the same.
  start (Fault::Stuck, 1, kRecoverOff);
  assert (hostAhitSet (1000) == 0 && !hostRecoverArmed ());
  assert (hostRead4k (0, 3, 1, out.data ()) == kIOReturnTimeout && m.resets == 0 && gRecover.recoveries == 0);
  assertQuarantined ();
  puts ("PASS: defaults: not armed without auto-hibernate (mode 2) or with mode 0: a timeout quarantines as before, nothing reset");
}

static void liveSwitch ()
{
  start ();
  assert (hostAhitSet (200000) == 22 && reg (0x18) == 0 && !gSnap.taken);
  assert (hostAhitSet (1000) == 0);
  assert (reg (0x18) == 0xfe8 && gPower.ahitRuntime == 0xfe8 && hostRecoverArmed () && gTestAhitIdleUs == 1000000);
  assert (gSnap.taken && gSnap.localOk == (1U << kSnapLocals) - 1 && gSnap.peerOk == 3 && gSnap.local[7] == 5 && gSnap.vendor[4] == 0x02000101);
  assert (has ("link snapshot for a host reset: 25 of 25 local and 2 of 2 device attributes"));
  assert (has ("auto-hibernate: on (machdep.native_ufs_ahit=1000): AHIT 00000fe8"));
  assert (hostAhitSet (5) == 0 && reg (0x18) == 0xc05 && gTestAhitIdleUs == 5000);   // Android's 5 ms (below the boot argument's 10)
  assert (hostAhitSet (150) == 0 && reg (0x18) == ((3U << 10) | 150) && gTestAhitIdleUs == 150000);
  // Off with the link active: AHIT 0, no exit.
  assert (hostAhitSet (0) == 0 && reg (0x18) == 0 && gPower.ahitRuntime == 0 && m.exitCommands == 0 && gTestAhitIdleUs == 0);
  assert (hostRecoverArmed ());   // armed from the first time on
  // Off with the link hibernated by the timer: brought out before the next doorbell (with AHIT 0 a doorbell would never complete).
  assert (hostAhitSet (1000) == 0);
  autoHibernated ();
  assert (hostAhitSet (0) == 0 && reg (0x18) == 0 && m.exitCommands == 1 && m.txState == 5);
  readOk ();
  assert (m.doorbellInHibern8 == 0 && !gRecover.closed);
  // Refusals: no AUTOH8, a held queue, a quarantined transport.
  start (); reg (0x00) &= ~(1U << 23); assert (hostAhitSet (1000) == 45 && reg (0x18) == 0);
  start (); gHostHeld = true; assert (hostAhitSet (1000) == 16); gHostHeld = false;
  start (); gHost.poisoned = true; assert (hostAhitSet (1000) == 5 && reg (0x18) == 0);
  start (Fault::AutoHibernate); assert (hostAhitSet (1000) == 5 && gPower.ahitRuntime == 0 && has ("read back 00000000"));
  // The hold's linger follows the idle time (CpuQos.h).
  UfsQos q;
  q.lingerUs = 10000; q.lingerCapUs = 5000; assert (ufsQosLinger (q) == 5000);
  q.lingerCapUs = 150000; assert (ufsQosLinger (q) == 10000);
  q.lingerCapUs = 0; assert (ufsQosLinger (q) == 10000);
  puts ("PASS: machdep.native_ufs_ahit: on (snapshot of 25 local + 2 device attributes and 8 vendor registers, recovery armed, the "
        "linger cap), change, off (a hibernated link brought out first), refusals");
}

static void transitions ()
{
  start ();
  assert (hostAhitSet (1000) == 0);
  for (unsigned k = 0; k < 3; ++k) {
    m.now += 2000000;            // the link idles past the timer
    autoHibernated ();
    readOk ();
  }
  assert (m.autoExits == 3 && gRecover.h8Enter >= 1 && gRecover.h8Exit >= 1 && gRecover.ah8Errors == 0 && gRecover.recoveries == 0);
  assert (gRecover.cold == 3);   // each first command after the gap paid the exit: counted, no spin, no service sample
  // the auto path's own enter/exit, inferred from the cold commands (AHIT-H8.md): one exit and its entry per cold completion
  assert (gRecover.ah8ExitsInferred == 3 && gRecover.ah8EntersInferred == 3);
  readOk ();                     // right after: warm
  assert (gRecover.cold == 3 && gRecover.warm >= 1);
  assert (gRecover.ah8ExitsInferred == 3 && gRecover.ah8EntersInferred == 3);   // the warm completion moves nothing
  puts ("PASS: the controller's own Hibern8 enter/exit counted (UHES/UHXS with PWR_LOCAL: no error), the first command after an idle "
        "gap marked cold");
}

static void ueDuringExit ()
{
  // The controller's Hibern8 exit at the doorbell fails (UE + UHXS with PWR_FATAL_ERROR, a PA_INIT error): the link tier.
  start (Fault::AutoExitUe, 1);
  assert (hostAhitSet (1000) == 0);
  m.now += 2000000;
  autoHibernated ();
  readOk ();
  assert (gRecover.ah8Errors == 1 && gRecover.uicErrors == 1 && gRecover.linkOk == 1 && gRecover.resetOk == 0 && m.resets == 0);
  assert (m.clears == 1 && m.exitCommands == 1 && gRecover.requeued == 1 && gTestIrqRestores == 1);
  assert (has ("recover 1: auto-hibernate exit error") && has (": link in "));
  assertHealthy (0xfe8);
  // The same with every software exit failing too: the link tier gives up, the host reset brings the link back.
  start (Fault::AutoExitUe, 1);
  assert (hostAhitSet (1000) == 0);
  m.now += 2000000;
  autoHibernated ();
  m.exitBroken = true;
  readOk ();
  assert (gRecover.linkOk == 0 && gRecover.resetOk == 1 && m.resets == 1 && m.linkStartups == 1 && m.pmcs == 1 && m.initSets == 1);
  assert (m.uaReported == 1 && gRecover.requeued == 1);
  for (auto &v : m.vendorBoot) assert (reg (v.first) == v.second);
  assert (m.dme[0x15680000] == 5 && m.peer[0x15a80000] == 2 && m.gear == 5);
  assert (has ("link tier FAILED at Hibern8 exit") && has (": host reset in "));
  assertHealthy (0xfe8);
  puts ("PASS: UE during the controller's Hibern8 exit: link tier (UTRLCLR, Hibern8 exit, NOP, requeue); with the exits failing, host "
        "reset (HCE, vendor registers, 25 attributes, link start-up, HS-G5 x2 again, fDeviceInit, unit attention, requeue); data intact");
}

static void linkLostAndTimeout ()
{
  start (Fault::LinkLost, 1);
  assert (hostAhitSet (1000) == 0);
  readOk ();
  assert (gRecover.linkOk == 0 && gRecover.resetOk == 1 && m.resets == 1 && gRecover.requeued == 1);
  assert (has ("fatal status") && has (": host reset in "));
  assertHealthy (0xfe8);
  // A command the device never answers (no status bit at all): the timeout, the link up: a host reset (the device may hold the task).
  start (Fault::Stuck, 1);
  assert (hostAhitSet (1000) == 0);
  const uint64_t t0 = m.now;
  readOk ();
  assert (gRecover.resetOk == 1 && gRecover.linkOk == 0 && m.stuck == 0 && has ("command timeout (timeout)"));
  assert (m.now - t0 < 1500000);   // the 1 s command timeout and the reset
  assertHealthy (0xfe8);
  puts ("PASS: a link lost (fatal ULLS) and a command timeout with the link up: host reset and requeue, never the link tier");
}

static void twoInFlight ()
{
  start (Fault::Stuck, 2);
  assert (hostAhitSet (1000) == 0);
  const uint8_t cdb[10] = { 0x28, 0, 0, 0, 0, 7, 0, 0, 1, 0 };
  uint64_t d0 = 0, d1 = 0;
  uint32_t s0 = 0, s1 = 0;
  const UfsSlot a = ufsSlot (0), b = ufsSlot (1);
  assert (hostScsiIssue (a, 0, cdb, 10, 2, 4096, 1000000, &d0, &s0) == 0);
  assert (hostScsiIssue (b, 0, cdb, 10, 2, 4096, 1000000, &d1, &s1) == 0);
  assert (m.stuck == (a.bit | b.bit));
  assert (hostScsiAwait (a, 0, 2, 4096, d0, &s0) == 0 && a.data[0] == 0x7b);
  assert (gRecover.recoveries == 1 && gRecover.requeued == 1 && gRecover.lastAbandoned == (a.bit | b.bit));
  assert (hostScsiAwait (b, 0, 2, 4096, d1, &s1) == 0 && b.data[0] == 0x7c);
  assert (gRecover.recoveries == 1 && gRecover.requeued == 2 && m.resets == 1);
  assert (has ("2 commands rung again"));
  assertHealthy (0xfe8);
  puts ("PASS: two commands in flight: one recovery, both rung again (the second by its own waiter, epoch changed), both complete");
}

static void beforeCommand ()
{
  start ();
  assert (hostAhitSet (1000) == 0);
  reg (0x20) |= 0x20000;         // a system bus fatal error between two commands
  readOk ();
  assert (gRecover.resetOk == 1 && has ("fatal status before a command"));
  assertHealthy (0xfe8);
  puts ("PASS: a fatal status found before a command: recovered, the command then built and run");
}

static void oneSlot ()
{
  start (Fault::Stuck, 1);
  ufs_test_slots (1);
  assert (hostAhitSet (1000) == 0);
  readOk ();
  assert (gRecover.resetOk == 1 && gRecover.requeued == 1 && m.lastSlot == 0);
  assertHealthy (0xfe8);
  puts ("PASS: a one-slot host: the recovery's commands on slot 0 with the waiting command saved and restored, then requeued");
}

static void bounded ()
{
  // A device that never answers again: both host resets fail at their NOP OUT; quarantined as before, the time bounded, no panic.
  start (Fault::StuckAll, 0);
  assert (hostAhitSet (1000) == 0);
  const uint64_t t0 = m.now;
  assert (hostRead4k (0, 3, 1, out.data ()) == kIOReturnTimeout);
  assert (gRecover.failed == 1 && gRecover.resetOk == 0 && m.resets == 2 && gPanics == 0 && m.now - t0 < 4000000);
  assert (has ("NOT recovered (host reset: no NOP IN at NOP OUT)"));
  assertQuarantined ();
  // A link start-up that never finds the device.
  start (Fault::Stuck, 1);
  assert (hostAhitSet (1000) == 0);
  m.fault = Fault::Stuck; m.faultLeft = 1;
  // (the stuck command first; then the start-up fault for the resets)
  {
    const uint8_t cdb[10] = { 0x28, 0, 0, 0, 0, 3, 0, 0, 1, 0 };
    uint64_t d = 0; uint32_t sc = 0;
    assert (hostScsiIssue (ufsSlot (0), 0, cdb, 10, 2, 4096, 1000000, &d, &sc) == 0);
    m.fault = Fault::LinkStartFail;
    assert (hostScsiAwait (ufsSlot (0), 0, 2, 4096, d, &sc) == kIOReturnTimeout);
  }
  assert (gRecover.failed == 1 && m.linkStartups == 6 && has ("no device present"));
  assertQuarantined ();
  // A command that fails after every recovery: kUfsRequeueMax rings, then the quarantine; the stop rule turned auto-hibernate off.
  start (Fault::Stuck, 0);
  assert (hostAhitSet (1000) == 0);
  assert (hostRead4k (0, 3, 1, out.data ()) == kIOReturnTimeout);
  assert (gRecover.recoveries == kUfsRequeueMax && gRecover.requeued == kUfsRequeueMax && gRecover.autoOff == 1);
  assert (gPower.ahitRuntime == 0 && reg (0x18) == 0 && has ("auto-hibernate OFF (stop rule"));
  assertQuarantined ();
  // Mode 1 (link tier only) and a link lost: no link-tier case, no reset: quarantined.
  start (Fault::LinkLost, 1, kRecoverLink);
  assert (hostAhitSet (1000) == 0);
  assert (hostRead4k (0, 3, 1, out.data ()) == kIOReturnIOError && m.resets == 0 && gRecover.failed == 1);
  assertQuarantined ();
  puts ("PASS: bounded failures: a device that never answers (two resets), no device at the link start-up, a command failing after "
        "every recovery (3 rings, the stop rule), mode 1 with a fatal status: each ends in the quarantine as before, no hang, no panic");
}

static void stopRule ()
{
  start (Fault::LinkLost, 0);
  assert (hostAhitSet (1000) == 0);
  for (unsigned k = 0; k < 2; ++k) { m.fault = Fault::LinkLost; m.faultLeft = 1; readOk (); }
  assert (gRecover.resetOk == 2 && gPower.ahitRuntime == 0xfe8);
  m.fault = Fault::LinkLost; m.faultLeft = 1;
  readOk ();
  assert (gRecover.resetOk == 3 && gRecover.autoOff == 1 && gPower.ahitRuntime == 0 && reg (0x18) == 0 && gTestAhitIdleUs == 0);
  assertHealthy (0);
  // Past the window the count starts again.
  start (Fault::LinkLost, 0);
  assert (hostAhitSet (1000) == 0);
  for (unsigned k = 0; k < 3; ++k) { m.fault = Fault::LinkLost; m.faultLeft = 1; readOk (); m.now += 700ULL * 1000000; }
  assert (gRecover.resetOk == 3 && gRecover.autoOff == 0 && gPower.ahitRuntime == 0xfe8);
  puts ("PASS: stop rule: 3 recoveries within 10 min with auto-hibernate on turn it off (the disk keeps running); spread out, no");
}

static void heal ()
{
  start (Fault::SpuriousUhes, 0);
  assert (hostAhitSet (1000) == 0);
  for (unsigned k = 0; k < kHealLimit + 4; ++k) readOk (100 + k);
  assert (gRecover.healed == kHealLimit && gRecover.ah8CountOnly && gRecover.ah8Errors >= kHealLimit + 4);
  assert (gRecover.resetOk == 0 && gRecover.linkOk == 0 && m.resets == 0 && m.clears == 0 && gRecover.requeued == 0);
  assert (gRecover.repolled == kHealLimit && has ("counted only from now on"));
  puts ("PASS: a suspect auto-hibernate event with the link up heals by itself (nothing reset, the command polled again); after 8 in "
        "a row the rule falls back to counting");
}

static void sleepAndTest ()
{
  // A suspend while a recovery runs: aborted (precondition), the link untouched.
  start ();
  assert (hostAhitSet (1000) == 0);
  gRecover.running = true;
  assert (!hostSuspend () && has ("a link recovery is in progress") && m.enterCommands == 0);
  gRecover.running = false;
  // A wake whose Hibern8 exits all fail: one host reset instead of the panic.
  start ();
  assert (hostAhitSet (1000) == 0);
  assert (hostSuspend () && m.txState == 1);
  m.exitBroken = true;
  assert (hostResume () && gPanics == 0 && gRecover.resetOk == 1 && m.resets == 1 && gPower.state == UfsPower::On && !gHostHeld);
  assert (has ("the link is back after a host reset"));
  assertHealthy (0xfe8);
  // The test entry: the link tier with the link hibernated by the timer (the exit path), then a host reset.
  start ();
  assert (hostAhitSet (1000) == 0);
  autoHibernated ();
  assert (hostRecoverTest (1) == 0 && gRecover.linkOk == 1 && m.exitCommands == 1 && m.resets == 0 && gRecover.tests == 1);
  assertHealthy (0xfe8);
  assert (hostRecoverTest (2) == 0 && gRecover.resetOk == 1 && m.resets == 1);
  assertHealthy (0xfe8);
  assert (hostRecoverTest (3) == 22);
  // UFS_AH8_CFG's clock control: set, and set again after a host reset.
  assert (hostAh8ClockSet (1) == 0 && reg (0xfc) == 0x3c);
  assert (hostRecoverTest (2) == 0 && reg (0xfc) == 0x3c);
  assert (hostAh8ClockSet (0) == 0 && reg (0xfc) == 0);
  // The state line.
  char line[1024];
  hostRecoverFormat (line, sizeof (line), 5, [] (uint64_t t) { return t; });
  if (getenv ("UFS_TEST_VERBOSE")) printf ("  %s\n", line);
  assert (strstr (line, "ahit_ms=1000 ahit=00000fe8") && strstr (line, "reset_ok=2") && strstr (line, "recover=2 armed=1 snapshot=1"));
  assert (strstr (line, "ah8_enters_inferred=0 ah8_exits_inferred=0 tx_fsm=5"));   // the appended fields (nothing cold in this arm)
  puts ("PASS: a suspend during a recovery aborts; a wake whose exits fail gets a host reset instead of the panic; "
        "machdep.native_ufs_recover_test 1 (with the Hibern8 exit) and 2; UFS_AH8_CFG clock control kept across a reset; the state line");
}

int main ()
{
  defaults ();
  liveSwitch ();
  transitions ();
  ueDuringExit ();
  linkLostAndTimeout ();
  twoInFlight ();
  beforeCommand ();
  oneSlot ();
  bounded ();
  stopRule ();
  heal ();
  sleepAndTest ();
  return 0;
}
