// SPDX-License-Identifier: BSD-2-Clause-Patent
// UniXNU-piano: native-ufs-irq=1 (CompletionIrq.h) with the production command and power code against the model (UfsModel.h).
// The model completes a command at its doorbell; here a completion can be deferred (the doorbell bit and the OCS come later, in the
// model's time), sets IS.UTRCS when its entry carries the I bit, and the line (IS & IE) reaches the handler, or does not (lost,
// late, duplicated, a storm). The waiter's sleep is the model's time passing until the handler announces the entry or the timeout.
// Single-threaded and deterministic; CompletionIrqRace.cpp runs the same handler and wait policy with real threads.
#define UFS_TEST_IRQ_PORT 1
#include "UfsModel.h"
#include "../CompletionIrq.h"

static UfsIrqCore gIrq;

struct Pending { unsigned entry; uint32_t ocs; uint64_t due; };
struct Sim {
  std::function<uint64_t (unsigned entry)> latency;   // absent: the model's own completion at the doorbell
  std::vector<Pending> pending;
  bool deliver = true;          // the line reaches the handler
  uint64_t deliverFrom = 0;     // ... from this time on
  unsigned duplicates = 0;      // extra handler entries after each delivery (they find nothing to deassert)
  uint32_t spinUs = 0;
  bool canBlock = true;
  uint64_t fatalAt = 0;         // the controller reports a fatal status at this time
  std::function<void ()> beforeDoorbell;   // runs when the doorbell is written, before the controller sees it
  unsigned services = 0, blocks = 0, spins = 0, strays = 0, strayLimit = 1000;
  bool lineDisabled = false, inService = false;
  std::vector<unsigned> announced;          // entries in the order the handler announced them
  std::vector<uint32_t> enables;            // every IE write
  std::vector<std::string> trace;           // "ie=<hex>" among the model's events (m.events)
};
static Sim sim;

struct TestIrqPort {
  uint64_t started;
  uint32_t status () { return reg (0x20); }
  void ack (uint32_t bits) { reg (0x20) &= ~bits; }
  uint32_t doorbell () { return reg (0x58); }
  void enable (uint32_t ie) { reg (0x24) = ie; sim.enables.push_back (ie); m.events.push_back ("ie=" + hex (ie)); }
  uint64_t now () { return m.now; }
  void completed (unsigned entry)
  {
    assert (gEntrySlot[entry] >= 0);
    sim.announced.push_back (entry);
    __atomic_add_fetch (&gSlotGen[gEntrySlot[entry]], 1, __ATOMIC_RELEASE);
  }
  bool stray () { if (++sim.strays > sim.strayLimit) sim.lineDisabled = true; return sim.lineDisabled; }
  bool canBlock () { return sim.canBlock; }
  uint64_t spinTicks () { return sim.spinUs; }
  uint64_t micros (uint64_t ticks) { return ticks; }
  void spin () { ++sim.spins; IODelay (2); }
  bool finished (unsigned entry)
  {
    return !(reg (0x58) & (1U << entry)) && (m.device[ufsSlotUtrdOffset (entry / 2) + 8] & 0xff) != 15;
  }
  bool block (unsigned entry, uint32_t seen, uint32_t us)
  {
    ++sim.blocks;
    const unsigned slot = unsigned (gEntrySlot[entry]);
    for (uint32_t waited = 0; waited < us; ++waited) {
      if (gSlotGen[slot] != seen) return true;
      IODelay (1);
    }
    return gSlotGen[slot] != seen;
  }
};

static uint32_t hostCompletionCount (unsigned slot) { return __atomic_load_n (&gSlotGen[slot], __ATOMIC_ACQUIRE); }
static bool hostInterruptMode () { return ufsIrqOn (gIrq) && !gHostPanic; }
static bool hostIrqIssue (uint32_t bit)
{
  if (!ufsIrqArmed (gIrq)) return false;
  ufsIrqBeforeDoorbell (gIrq, bit);
  return true;
}
static void hostIrqQuiesce (bool quiesce)
{
  if (!ufsIrqArmed (gIrq)) return;
  gIrq.quiesced = quiesce;
  TestIrqPort port = { 0 };
  ufsIrqApply (port, gIrq);
}
static void hostWaitCompletion (unsigned slot, uint32_t seen, uint64_t started, uint32_t bytes, uint64_t *slept)
{
  TestIrqPort port = { started };
  ufsIrqWait (port, gIrq, gSlotGeom[slot].entry, seen, started, bytes, slept);
}

static bool entryAnnounces (unsigned entry)
{
  return (*reinterpret_cast<const uint32_t *> (m.device.data () + ufsSlotUtrdOffset (entry / 2)) >> 24) & 1;
}

// The line: while (IS & IE) is not zero and it reaches the CPU, the handler runs (a level line: again until it is deasserted).
static void line ()
{
  if (sim.inService) return;
  sim.inService = true;
  for (unsigned guard = 0; (reg (0x20) & reg (0x24)) && sim.deliver && m.now >= sim.deliverFrom && !sim.lineDisabled; ++guard) {
    assert (guard < 100000 && "the handler does not deassert the line");
    TestIrqPort port = { 0 };
    ++sim.services;
    ufsIrqService (port, gIrq, &gOutstanding);
    for (unsigned k = 0; k < sim.duplicates && !sim.lineDisabled; ++k) { ++sim.services; ufsIrqService (port, gIrq, &gOutstanding); }
  }
  sim.inService = false;
}

static void settle ()
{
  for (size_t i = 0; i < sim.pending.size ();) {
    const Pending p = sim.pending[i];
    if (p.due > m.now) { ++i; continue; }
    sim.pending.erase (sim.pending.begin () + long (i));
    *reinterpret_cast<uint32_t *> (m.device.data () + ufsSlotUtrdOffset (p.entry / 2) + 8) = p.ocs;
    reg (0x58) &= ~(1U << p.entry);
    if (entryAnnounces (p.entry)) reg (0x20) |= 1;
  }
  if (sim.fatalAt && m.now >= sim.fatalAt) { sim.fatalAt = 0; reg (0x20) |= 0x20000; }
  line ();
}

static uint64_t simIo (unsigned op, uint64_t address, uint64_t value, void *bytes)
{
  if (op == 1 && address == 0x58) {
    if (sim.beforeDoorbell) sim.beforeDoorbell ();
    const uint32_t held = reg (0x58), bit = uint32_t (value);
    const unsigned entry = unsigned (__builtin_ctz (bit));
    io (op, address, value, bytes);
    uint32_t *ocs = reinterpret_cast<uint32_t *> (m.device.data () + ufsSlotUtrdOffset (entry / 2) + 8);
    const bool completed = !(reg (0x58) & bit) && (*ocs & 0xff) != 15;
    reg (0x58) = held | (reg (0x58) & bit);
    if (completed && sim.latency) {
      sim.pending.push_back ({ entry, *ocs, m.now + sim.latency (entry) });
      *ocs = 0x0f;
      reg (0x58) |= bit;
    } else if (completed && entryAnnounces (entry)) {
      reg (0x20) |= 1;
    }
    settle ();
    return 0;
  }
  const uint64_t result = io (op, address, value, bytes);
  if (op == 4 || op == 5) settle ();
  return result;
}

// The transport up as at the end of the bring-up; `arm`: native-ufs-irq=1 with the line attached and the mode on.
static void start (bool arm, Fault fault = Fault::None)
{
  reset (fault);
  callback = simIo;
  sim = Sim {};
  gIrq = UfsIrqCore {};
  for (unsigned s = 0; s < kSlots; ++s) gSlotGen[s] = 0;
  if (arm) {
    gIrq.armed = gIrq.wanted = true;
    TestIrqPort port = { 0 };
    assert (ufsIrqApply (port, gIrq) && reg (0x24) == kUfsIrqSources);
  }
}

static IOReturn testUnitReady (uint32_t *scsi) { uint8_t tur[6] = {}; return ufs_test_scsi (0, tur, 6, false, 0, scsi); }

static void offIsToday ()
{
  start (false);
  bool rungBefore = false;
  sim.beforeDoorbell = [&] { rungBefore = gOutstanding & 1; };
  sim.latency = [] (unsigned) { return 300; };
  uint32_t scsi = 0;
  assert (hostNop () == 0 && testUnitReady (&scsi) == 0 && scsi == 0);
  assert (rungBefore);                                           // the outstanding bit before the doorbell, as always
  assert (!entryAnnounces (0) && sim.enables.empty () && reg (0x24) == 0 && sim.services == 0);
  assert (sim.blocks == 0 && sim.spins > 100 && gIrq.stats.sleeps == 0 && gIrq.stats.polls == 0 && gSlotGen[0] == 0);
  assert (ufsIrqState (gIrq) == kUfsIrqNever && !hostInterruptMode ());
  // A sleep without the switch writes nothing either.
  assert (hostSuspend () && hostResume () && sim.enables.empty ());
  puts ("PASS: without native-ufs-irq: no I bit, IE never written (also across a sleep), the outstanding bit before the doorbell, "
        "every wait the 2 us poll");
}

static void completesByInterrupt ()
{
  start (true);
  bool rungBefore = true;
  sim.beforeDoorbell = [&] { rungBefore = gOutstanding & 1; };
  sim.latency = [] (unsigned) { return 300; };
  const uint64_t t0 = m.now;
  assert (hostNop () == 0);
  const uint64_t spent = m.now - t0;
  assert (!rungBefore && entryAnnounces (0));                    // the doorbell before the outstanding bit; the I bit
  assert (spent >= 300 && spent < 400);                          // woken at the completion, not at the 1 ms timeout
  assert (sim.services == 1 && sim.blocks == 1 && sim.spins == 0 && !(reg (0x20) & 1) && gSlotGen[0] == 1);
  const UfsIrqStats &s = gIrq.stats;
  assert (s.entries == 1 && s.acks == 1 && s.completions == 1 && s.perEntry[1] == 1 && s.strays == 0);
  assert (s.sleeps == 1 && s.wokeIrq == 1 && s.wokeTimeout == 0 && s.misses == 0 && s.sleptTicks >= 290 && s.sleptTicks <= spent);
  assert (gOutstanding == 0 && !gHost.poisoned);
  // The spin budget: a command that finishes inside it never sleeps; the handler still acknowledges it.
  start (true);
  sim.latency = [] (unsigned) { return 300; };
  sim.spinUs = 500;
  assert (hostNop () == 0);
  assert (sim.blocks == 0 && sim.spins > 50 && gIrq.stats.polls == sim.spins && gIrq.stats.sleeps == 0 && gIrq.stats.acks == 1);
  // ... and one that runs past it sleeps for the rest.
  sim.latency = [] (unsigned) { return 2000; };
  assert (hostNop () == 0 && sim.blocks == 2 && gIrq.stats.wokeTimeout == 1 && gIrq.stats.wokeIrq == 1 && gIrq.stats.misses == 0);
  assert (gIrq.stats.sleptTicks >= 1400);                        // a timeout with the command still running is not a miss
  // A caller that cannot block (interrupts or preemption off) polls.
  start (true);
  sim.latency = [] (unsigned) { return 300; };
  sim.canBlock = false;
  assert (hostNop () == 0 && sim.blocks == 0 && gIrq.stats.polls > 50 && gIrq.stats.acks == 1);
  // The model's own completion at the doorbell (faster than the first poll): no wait at all.
  start (true);
  assert (hostNop () == 0 && sim.blocks == 0 && sim.spins == 0 && gIrq.stats.acks == 1 && gIrq.stats.completions <= 1);
  // The panic path polls and acknowledges by itself.
  start (true);
  sim.latency = [] (unsigned) { return 300; };
  gHostPanic = true;
  assert (!hostInterruptMode ());
  gHostPanic = false;
  puts ("PASS: a completion wakes its waiter (300 us, not the timeout), the doorbell is rung before the outstanding bit, UTRCS "
        "acknowledged by the handler; the spin budget; a caller that cannot block polls");
}

static void ordering ()
{
  // Four commands in flight on four slots, finishing in another order than they are collected.
  start (true);
  const uint64_t latency[4] = { 900, 300, 600, 100 };
  sim.latency = [&] (unsigned entry) { return latency[entry / 2]; };
  uint8_t tur[6] = {};
  uint64_t deadline[4];
  uint32_t scsi[4];
  for (unsigned s = 0; s < 4; ++s) assert (hostScsiIssue (ufsSlot (s), 0, tur, 6, 0, 0, 200000, &deadline[s], &scsi[s]) == 0);
  assert (gOutstanding == 0x55 && reg (0x58) == 0x55);
  for (unsigned s = 0; s < 4; ++s) assert (hostScsiAwait (ufsSlot (s), 0, 0, 0, deadline[s], &scsi[s]) == 0 && scsi[s] == 0);
  // First announces in the order of completion; an entry not collected yet is woken again by the next entry of the handler
  // (nobody waits for it), and counted once.
  std::vector<unsigned> first;
  for (unsigned entry : sim.announced) if (std::find (first.begin (), first.end (), entry) == first.end ()) first.push_back (entry);
  assert ((first == std::vector<unsigned> { 6, 2, 4, 0 }) && gSlotGen[0] == 1 && gSlotGen[3] == 4);
  const UfsIrqStats &s = gIrq.stats;
  assert (s.entries == 4 && s.completions == 4 && s.perEntry[1] == 4 && s.sleeps == 1 && s.wokeIrq == 1 && s.wokeTimeout == 0);
  assert (gOutstanding == 0 && reg (0x58) == 0 && gIrq.notified == 0x55);
  // Collected in the reverse order: every waiter sleeps for its own entry only.
  start (true);
  sim.latency = [&] (unsigned entry) { return latency[entry / 2]; };
  for (unsigned k = 0; k < 4; ++k) assert (hostScsiIssue (ufsSlot (k), 0, tur, 6, 0, 0, 200000, &deadline[k], &scsi[k]) == 0);
  assert (hostScsiAwait (ufsSlot (3), 0, 0, 0, deadline[3], &scsi[3]) == 0 && m.now < 250 && gSlotGen[0] == 0);
  assert (hostScsiAwait (ufsSlot (1), 0, 0, 0, deadline[1], &scsi[1]) == 0 && gSlotGen[2] == 0);
  assert (hostScsiAwait (ufsSlot (2), 0, 0, 0, deadline[2], &scsi[2]) == 0 && gSlotGen[0] == 0);
  assert (hostScsiAwait (ufsSlot (0), 0, 0, 0, deadline[0], &scsi[0]) == 0);
  assert (gIrq.stats.sleeps == 4 && gIrq.stats.wokeIrq == 4 && gIrq.stats.wokeTimeout == 0 && gIrq.stats.misses == 0);
  // Three finish together: one entry of the handler announces all three.
  start (true);
  const uint64_t base = m.now;
  sim.latency = [&] (unsigned entry) { return base + (entry == 6 ? 900 : 400) - m.now; };   // three at the same instant
  for (unsigned k = 0; k < 4; ++k) assert (hostScsiIssue (ufsSlot (k), 0, tur, 6, 0, 0, 200000, &deadline[k], &scsi[k]) == 0);
  for (unsigned k = 0; k < 4; ++k) assert (hostScsiAwait (ufsSlot (k), 0, 0, 0, deadline[k], &scsi[k]) == 0);
  assert (gIrq.stats.entries == 2 && gIrq.stats.completions == 4 && gIrq.stats.perEntry[3] == 1 && gIrq.stats.perEntry[1] == 1);
  // A slot used again: its entry's announce is forgotten before the next doorbell and it is announced again.
  const uint32_t gen = gSlotGen[0];
  sim.latency = [] (unsigned) { return 300; };
  for (unsigned k = 0; k < 20; ++k) assert (hostNop () == 0);
  assert (gSlotGen[0] == gen + 20 && gIrq.stats.completions == 24 && gIrq.stats.wokeTimeout == 0 && gIrq.stats.misses == 0);
  puts ("PASS: completion ordering: four in flight finishing out of order, each announced once and each waiter woken for its own "
        "entry; three finishing together in one handler entry; a reused slot announced again");
}

static void duplicatesAndStorm ()
{
  // Every delivery followed by two more handler entries that find nothing to deassert.
  start (true);
  sim.latency = [] (unsigned) { return 300; };
  sim.duplicates = 2;
  for (unsigned k = 0; k < 10; ++k) assert (hostNop () == 0);
  assert (gSlotGen[0] == 10 && gIrq.stats.completions == 10 && gIrq.stats.acks == 10 && gIrq.stats.strays == 20);
  assert (gIrq.stats.wokeIrq == 10 && gIrq.stats.misses == 0 && ufsIrqState (gIrq) == kUfsIrqOn && reg (0x24) == kUfsIrqSources);
  // A handler entry between the announce's reset and the doorbell, and one between the doorbell and the outstanding bit, with
  // UTRCS left set by somebody else: neither announces the command that is not finished.
  start (true);
  sim.latency = [] (unsigned) { return 300; };
  unsigned early = 0;
  sim.beforeDoorbell = [&] { reg (0x20) |= 1; line (); early = unsigned (sim.announced.size ()); };
  assert (hostNop () == 0 && early == 0 && gSlotGen[0] == 1 && gIrq.stats.perEntry[0] == 1 && gIrq.stats.wokeIrq == 1);
  // A late interrupt for a command already collected by its timeout, while the slot's next command is in flight: not announced
  // early, announced once when it finishes.
  start (true);
  uint64_t next = 300;
  sim.latency = [&] (unsigned) { return next; };
  sim.deliverFrom = 1100;
  assert (hostNop () == 0 && gIrq.stats.wokeTimeout == 1 && gIrq.stats.misses == 1 && gSlotGen[0] == 0);
  next = 2000;
  const uint64_t t0 = m.now;
  assert (hostNop () == 0 && m.now - t0 >= 2000 && gSlotGen[0] == 1 && gIrq.stats.perEntry[0] >= 1 && gIrq.stats.wokeIrq == 1);
  assert (gIrq.missRun == 0 && ufsIrqState (gIrq) == kUfsIrqOn);
  // A storm: entries with nothing to deassert until the guard disables the line; the mode goes off, the source is masked, and
  // commands complete by polling.
  start (true);
  sim.strayLimit = 50;
  TestIrqPort port = { 0 };
  for (unsigned k = 0; k < 60; ++k) ufsIrqService (port, gIrq, &gOutstanding);
  assert (sim.lineDisabled && ufsIrqState (gIrq) == kUfsIrqStorm && !ufsIrqOn (gIrq) && reg (0x24) == 0 && gIrq.stats.strays == 60 && sim.strays == 60);
  sim.latency = [] (unsigned) { return 300; };
  assert (hostNop () == 0 && sim.blocks == 0 && sim.spins > 50 && !gHost.poisoned);
  puts ("PASS: duplicate and spurious interrupts announce nothing twice; a handler entry before the doorbell or before the "
        "outstanding bit announces nothing; a late interrupt does not announce the slot's next command; a storm ends in polling");
}

static void lostInterrupts ()
{
  // The line never delivers: every command is found by its waiter's timeout; after kUfsIrqMissLimit in a row the mode is off.
  start (true);
  sim.latency = [] (unsigned) { return 300; };
  sim.deliver = false;
  for (unsigned k = 0; k < kUfsIrqMissLimit; ++k) {
    const uint64_t t0 = m.now;
    assert (ufsIrqOn (gIrq) && hostNop () == 0 && m.now - t0 >= 1000 && m.now - t0 < 1100);
  }
  const UfsIrqStats &s = gIrq.stats;
  assert (s.misses == kUfsIrqMissLimit && s.wokeTimeout == kUfsIrqMissLimit && s.wokeIrq == 0 && s.fallbacks == 1 && s.entries == 0);
  assert (ufsIrqState (gIrq) == kUfsIrqLost && !ufsIrqOn (gIrq) && reg (0x24) == 0 && !hostInterruptMode ());
  const unsigned blocks = sim.blocks;
  for (unsigned k = 0; k < 5; ++k) {
    const uint64_t t0 = m.now;
    assert (hostNop () == 0 && m.now - t0 < 400);                // polling again: no 1 ms penalty
  }
  assert (sim.blocks == blocks && s.fallbacks == 1 && !gHost.poisoned);
  // The live switch tries again; with the line back it stays on.
  sim.deliver = true;
  gIrq.lost = false;
  TestIrqPort port = { 0 };
  assert (ufsIrqApply (port, gIrq) && gIrq.missRun == 0);
  for (unsigned k = 0; k < 20; ++k) assert (hostNop () == 0);
  assert (ufsIrqState (gIrq) == kUfsIrqOn && s.wokeIrq == 20 && s.misses == kUfsIrqMissLimit);
  // Misses that are not in a row (an announced wake between them) never switch the mode off.
  start (true);
  sim.latency = [] (unsigned) { return 300; };
  for (unsigned k = 0; k < 40; ++k) {
    sim.deliver = k % 4 == 3;
    sim.deliverFrom = 0;
    assert (hostNop () == 0);
    sim.deliver = true;                                           // the line again: UTRCS left by the lost one is acknowledged
    line ();
  }
  assert (ufsIrqState (gIrq) == kUfsIrqOn && gIrq.stats.misses == 30 && gIrq.stats.wokeIrq == 10 && gIrq.stats.fallbacks == 0);
  // The switch off while a waiter sleeps: the sleeper times out, finds its command and polls from then on.
  start (true);
  sim.latency = [] (unsigned) { return 600; };
  uint8_t tur[6] = {};
  uint64_t deadline;
  uint32_t scsi;
  assert (hostScsiIssue (ufsSlot (0), 0, tur, 6, 0, 0, 200000, &deadline, &scsi) == 0);
  gIrq.wanted = false;
  assert (!ufsIrqApply (port, gIrq) && reg (0x24) == 0 && ufsIrqState (gIrq) == kUfsIrqSwitchedOff);
  assert (hostScsiAwait (ufsSlot (0), 0, 0, 0, deadline, &scsi) == 0 && sim.blocks == 0 && gIrq.stats.misses == 0);
  assert (reg (0x20) & 1);                                        // nobody acknowledged: the next issue does, as without the switch
  assert (hostNop () == 0 && sim.services == 0);
  gIrq.wanted = true;
  assert (ufsIrqApply (port, gIrq));
  line ();
  assert (hostNop () == 0 && gIrq.stats.wokeIrq == 1);
  puts ("PASS: lost interrupts: each command found by its waiter's timeout; 8 in a row switch to polling (IE 0, no 1 ms penalty "
        "after); the switch tries again; scattered misses do not switch; the live switch off and on with a command in flight");
}

static void commandTimeoutAndFatal ()
{
  // A command the device never completes (the doorbell clears, the OCS never comes): the waiter's naps grow to 8 ms and the
  // command's own deadline ends it, quarantined as with polling.
  start (true, Fault::Timeout);
  const uint64_t t0 = m.now;
  uint32_t scsi = 0;
  assert (testUnitReady (&scsi) == kIOReturnTimeout && gHost.poisoned && !gHost.ready);
  assert (m.now - t0 >= 200000 && m.now - t0 < 210000);
  assert (gIrq.stats.sleeps >= 25 && gIrq.stats.sleeps <= 40 && gIrq.stats.wokeIrq == 0 && gIrq.stats.misses == 0);
  assertQuarantined ();
  // A fatal status while the waiter sleeps: the handler masks the source without clearing the evidence, wakes the waiter, and the
  // waiter quarantines the transport at once.
  start (true);
  sim.latency = [] (unsigned) { return 50000; };
  sim.fatalAt = 400;
  const uint64_t t1 = m.now;
  assert (hostNop () != 0 && gHost.poisoned && m.now - t1 < 600);
  assert ((reg (0x20) & 0x20000) && reg (0x24) == 0 && ufsIrqState (gIrq) == kUfsIrqFatal && gIrq.stats.fatal == 1 && sim.services == 1);
  assert (gSlotGen[0] == 1);
  // The model's own fatal fault at the doorbell.
  start (true, Fault::Fatal);
  assert (hostNop () != 0 && gHost.poisoned && ufsIrqState (gIrq) == kUfsIrqFatal && reg (0x24) == 0);
  // Final: the switch cannot turn a failed line on again.
  TestIrqPort port = { 0 };
  gIrq.wanted = true;
  assert (!ufsIrqApply (port, gIrq) && reg (0x24) == 0);
  puts ("PASS: a command that never completes ends at its own deadline (naps of 1..8 ms, quarantine as with polling); a fatal "
        "status wakes the sleeper at once, the source masked and the status kept");
}

static void proof ()
{
  // As hostEnableInterrupt: on, one TEST UNIT READY, the handler must have acknowledged it.
  const auto prove = [] {
    uint32_t pauses = 0;
    const bool ok = ufsIrqProve (gIrq, [] { uint32_t scsi = 0; return testUnitReady (&scsi) == kIOReturnSuccess; },
                                 [&] { ++pauses; IOSleep (1); }, 20);
    return std::make_pair (ok, pauses);
  };
  start (true);
  sim.latency = [] (unsigned) { return 60; };
  sim.spinUs = 200;
  assert (prove () == std::make_pair (true, 0U));
  // The interrupt arrives 5 ms late (the first delivery after the attach): still proven.
  start (true);
  sim.spinUs = 200;
  sim.deliverFrom = 5000;
  auto late = prove ();
  assert (late.first && late.second >= 4 && late.second <= 6);
  // Not delivered: unproven; disarmed, IE 0, and the next command carries no I bit.
  start (true);
  sim.spinUs = 200;
  sim.deliver = false;
  assert (prove () == std::make_pair (false, 20U));
  gIrq.armed = false;
  TestIrqPort port = { 0 };
  assert (!ufsIrqApply (port, gIrq) && reg (0x24) == 0 && ufsIrqState (gIrq) == kUfsIrqNever);
  assert (hostNop () == 0 && !entryAnnounces (0) && sim.blocks == 0);
  // The command itself fails: unproven.
  start (true, Fault::CheckCondition);
  assert (!prove ().first);
  puts ("PASS: the start's proof: one TEST UNIT READY acknowledged by the handler (also 5 ms late); undelivered or a failed command "
        "disarms: IE 0, no I bit, polling");
}

static void power ()
{
  // A system sleep: the source masked before the link command, the link commands and the wake's NOP OUT polled, unmasked when
  // the queue is released; the first command after it completes by interrupt.
  start (true);
  sim.latency = [] (unsigned) { return 300; };
  m.events.clear ();
  assert (hostSuspend () && gPower.state == UfsPower::Suspended);
  assert ((m.events == std::vector<std::string> { "ie=0", "get", "uic17", "get" }));
  assert (ufsIrqState (gIrq) == kUfsIrqQuiesced && !ufsIrqOn (gIrq) && reg (0x24) == 0 && sim.services == 0);
  const unsigned blocks = sim.blocks;
  assert (hostResume ());
  assert ((m.events == std::vector<std::string> { "ie=0", "get", "uic17", "get", "get", "uic18", "get", "nop", "ie=" + hex (kUfsIrqSources) }));
  assert (sim.blocks == blocks && ufsIrqState (gIrq) == kUfsIrqOn && reg (0x24) == kUfsIrqSources && !gHostHeld);
  assert (hostNop () == 0 && gIrq.stats.wokeIrq == 1 && gIrq.stats.misses == 0 && !gHost.poisoned);
  // With a writable window the cache sync runs before the mask (by interrupt), the link after it.
  start (true);
  sim.latency = [] (unsigned) { return 300; };
  assert (hostStoreOpen (100, 64));
  m.events.clear ();
  assert (hostSuspend () && (m.events == std::vector<std::string> { "sync", "ie=0", "get", "uic17", "get" }) && gIrq.stats.wokeIrq == 1);
  assert (hostResume () && reg (0x24) == kUfsIrqSources);
  // An aborted suspend (the enter refused): the link back, the source unmasked, the queue released.
  start (true, Fault::EnterResult);
  assert (!hostSuspend () && gPower.state == UfsPower::On && !gHostHeld);
  assert (ufsIrqState (gIrq) == kUfsIrqOn && reg (0x24) == kUfsIrqSources);
  // Aborted before the mask (a veto): nothing but the unmask's rewrite.
  start (true);
  gPowerVeto = "test";
  assert (!hostSuspend () && ufsIrqState (gIrq) == kUfsIrqOn && reg (0x24) == kUfsIrqSources);
  // Ten sleeps in a row with I/O between them.
  start (true);
  sim.latency = [] (unsigned) { return 300; };
  for (unsigned k = 0; k < 10; ++k) { assert (hostSuspend () && hostResume () && hostNop () == 0); }
  assert (gIrq.stats.wokeIrq == 10 && gIrq.stats.wokeTimeout == 0 && gIrq.stats.strays == 0 && gPower.resumes == 10);
  // The switch off during the sleep stays off after it.
  assert (hostSuspend ());
  gIrq.wanted = false;
  TestIrqPort port = { 0 };
  assert (!ufsIrqApply (port, gIrq));
  assert (hostResume () && ufsIrqState (gIrq) == kUfsIrqSwitchedOff && reg (0x24) == 0 && hostNop () == 0);
  puts ("PASS: a system sleep: IE 0 before the Hibern8 enter (after the cache sync), the link commands and the wake's NOP polled, "
        "IE back when the queue is released, also after an aborted suspend; ten sleeps with I/O between");
}

static void counters ()
{
  start (true);
  sim.latency = [] (unsigned) { return 300; };
  for (unsigned k = 0; k < 7; ++k) assert (hostNop () == 0);
  char line[768];
  const int n = ufsIrqFormat (gIrq, line, sizeof (line), 60, 7, 0, [] (uint64_t ticks) { return ticks; });
  assert (n > 0 && size_t (n) < sizeof (line));
  const std::string text = line;
  for (const char *needle : { "state=on on=1 spin_us=60 entries=7 acks=7 strays=0 fatal=0 completions=7 per_irq_x1000=1000 hist0=0 hist1=7 ",
                              " sleeps=7 ", " woke_irq=7 woke_timeout=0 misses=0 fallbacks=0 ", " line_count=7 line_strays=0" })
    assert (text.find (needle) != std::string::npos);
  assert (gIrq.stats.sleptTicks >= 7 * 290 && gIrq.stats.wakeMaxTicks <= 4);
  puts ("PASS: the counters' line (interrupts, completions per interrupt and its histogram, sleeps and slept time, wake latency)");
}

// UniXNU-piano 2026-11-29 (ufs-slots): where the waits' time goes (RootCommands.h gWaitStats): all polled without the switch, all
// slept with it at the new default budget 0, all polled inside a spin budget.
static void waitAccounting ()
{
  start (false);
  sim.latency = [] (unsigned) { return 300; };
  gWaitStats = UfsWaitStats {};
  assert (hostNop () == 0);
  assert (gWaitStats.commands == 1 && gWaitStats.sleepTicks == 0 && gWaitStats.spinTicks >= 290 && gWaitStats.spinTicks <= 400);
  start (true);
  sim.latency = [] (unsigned) { return 300; };
  gWaitStats = UfsWaitStats {};
  assert (hostNop () == 0 && sim.spins == 0 && sim.blocks == 1);          // budget 0: asleep at the first running poll
  assert (gWaitStats.commands == 1 && gWaitStats.sleepTicks >= 290 && gWaitStats.spinTicks <= 10);
  start (true);
  sim.latency = [] (unsigned) { return 300; };
  sim.spinUs = 500;
  gWaitStats = UfsWaitStats {};
  assert (hostNop () == 0 && sim.blocks == 0);
  // The model's clock also moves 1 per read: the spins themselves are 2 of every 3 ticks of the wait.
  assert (gWaitStats.sleepTicks == 0 && gWaitStats.spinTicks >= 290 && gIrq.stats.spinTicks >= 190 && gIrq.stats.spinTicks == 2ULL * sim.spins);
  puts ("PASS: wait accounting: polled time without the switch, slept time with it at budget 0, polled time inside a spin budget");
}

// native-ufs-irq-spin=auto (CompletionIrq.h ufsIrqAutoBudget): spin only for small commands, only while the hand-off is slower than
// the device, at most kUfsIrqSpinners at once, one small wait in 16 sleeps to keep measuring; nothing measured: sleep.
static void autoSpin ()
{
  std::vector<uint8_t> buffer (131072);
  auto arm = [] (uint64_t wake, uint64_t small) {
    start (true);
    sim.latency = [] (unsigned) { return 300; };
    gIrq.autoSpin = true;
    gIrq.autoCapTicks = 1000;
    gIrq.wakeEwma = wake;
    gIrq.smallEwma = small;
  };
  // The budget itself: unknown and large commands never spin; capped at 2 x the device time and at autoCapTicks; 1 in 16 sampled.
  arm (500, 300);
  assert (ufsIrqAutoBudget (gIrq, 0, 7) == 0 && ufsIrqAutoBudget (gIrq, 32768, 7) == 0);
  unsigned sampled = 0;
  uint64_t budget = 0;
  for (uint64_t t = 1; t <= 16000; ++t) { const uint64_t b = ufsIrqAutoBudget (gIrq, 4096, t); if (!b) ++sampled; else budget = b; }
  assert (sampled > 800 && sampled < 1200 && budget == 600);
  gIrq.smallEwma = 700;
  assert (ufsIrqAutoBudget (gIrq, 4096, 3) == 0 || ufsIrqAutoBudget (gIrq, 4096, 3) == 1000);
  gIrq.wakeEwma = 0;
  assert (ufsIrqAutoBudget (gIrq, 4096, 3) == 0);
  // Nothing measured yet: a small read sleeps, and that sleep measures both averages (device 300, hand-off a few ticks).
  arm (0, 0);
  assert (hostRead4k (0, 9, 1, buffer.data ()) == 0 && sim.blocks == 1 && sim.spins == 0);
  assert (gIrq.smallEwma >= 290 && gIrq.smallEwma <= 310 && gIrq.wakeEwma >= 1 && gIrq.wakeEwma <= 10);
  // The hand-off faster than the device (the model's): small reads keep sleeping.
  for (unsigned k = 0; k < 8; ++k) assert (hostRead4k (0, 9 + k, 1, buffer.data ()) == 0);
  assert (sim.spins == 0 && sim.blocks == 9 && gIrq.stats.autoSleeps >= 9);
  // The hand-off slower than the device: small reads spin (no sleep) unless sampled; a 128 KiB read sleeps at once.
  unsigned spun = 0, slept = 0;
  for (unsigned k = 0; k < 64; ++k) {
    arm (500, 300);
    assert (hostRead4k (0, 40 + k, 1, buffer.data ()) == 0);
    if (sim.blocks) ++slept; else if (sim.spins) ++spun;
  }
  assert (spun >= 48 && spun + slept == 64);
  arm (500, 300);
  assert (hostRead4k (0, 200, 32, buffer.data ()) == 0 && sim.blocks == 1 && sim.spins == 0);
  // Two waits already spinning: a third sleeps instead (counted), and the spinner count is back where it was.
  arm (500, 300);
  gIrq.spinning = kUfsIrqSpinners;
  assert (hostRead4k (0, 300, 1, buffer.data ()) == 0 && sim.spins == 0 && sim.blocks == 1);
  assert (gIrq.stats.autoCapped >= 1 && gIrq.spinning == kUfsIrqSpinners);
  // The mode off (lost interrupts, or never proven): every wait polls, whatever auto says.
  arm (500, 300);
  gIrq.lost = true;
  { TestIrqPort port = { 0 }; assert (!ufsIrqApply (port, gIrq)); }
  assert (hostRead4k (0, 301, 1, buffer.data ()) == 0 && sim.blocks == 0 && sim.spins > 80 && gIrq.stats.sleeps == 0);
  // The counters' line names the mode and the averages.
  arm (500, 300);
  char line[1024];
  ufsIrqFormat (gIrq, line, sizeof (line), 0, 0, 0, [] (uint64_t ticks) { return ticks; });
  assert (std::string (line).find (" auto=1 spun_us=0 wake_ewma_us=500 small_ewma_us=300 ") != std::string::npos);
  printf ("PASS: native-ufs-irq-spin=auto: unknown or large commands sleep, the averages from the first sleep, sleep while the hand-off "
          "is faster than the device, spin otherwise (%u of 64 small reads spun, %u sampled), at most %u spinners, polling with the "
          "mode off\n", spun, slept, kUfsIrqSpinners);
}

int main ()
{
  offIsToday ();
  completesByInterrupt ();
  ordering ();
  duplicatesAndStorm ();
  lostInterrupts ();
  commandTimeoutAndFatal ();
  proof ();
  power ();
  counters ();
  waitAccounting ();
  autoSpin ();
  return 0;
}
