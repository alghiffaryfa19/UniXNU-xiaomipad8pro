// SPDX-License-Identifier: BSD-2-Clause-Patent
// UniXNU-piano: native-ufs-irq=1 (CompletionIrq.h) with the production command and power code against the model (UfsModel.h).
// The model completes a command at its doorbell; here a completion can be deferred (the doorbell bit and the OCS come later, in the
// model's time), sets IS.UTRCS when its entry carries the I bit, and the line (IS & IE) reaches the handler, or does not (lost,
// late, duplicated, a storm). The waiter's sleep is the model's time passing until the handler announces the entry or the timeout.
// Single-threaded and deterministic; CompletionIrqRace.cpp runs the same handler and wait policy with real threads.
#define UFS_TEST_IRQ_PORT 1
#define UFS_TEST_WAIT_PORT 1
#include "UfsModel.h"
#include "../CompletionIrq.h"

static UfsIrqCore gIrq;
static volatile uint32_t gUicGen = 0;   // k11-ufs-irq: the UIC command's announce count (the port's uicDone kicks it)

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
  uint64_t uicLatency = 0;      // k11-ufs-irq: the model completes a UIC command this many us after its submit (0: at once)
  uint64_t uicDue = 0;          // the deferred UIC completion's time
  unsigned uicBlocks = 0, uicPolls = 0, uicWakes = 0;   // the UIC waiter: sleeps, poll reads, announces that woke it
  unsigned services = 0, blocks = 0, spins = 0, strays = 0, strayLimit = 1000, naps = 0;
  unsigned aggrResets = 0;      // ufs-iacr: port.aggrReset calls (one per handled UTRCS batch, none for strays or UCCS-only)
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
  // ufs-iacr (CompletionIrq.h): counted always, written only while the aggregation is active on the controller
  // (gUfsIacrActive: native-ufs-iacr=1 AND the parameters verified — a write after a fallback would re-enable IAEN).
  void aggrReset () { ++sim.aggrResets; if (gUfsIacrActive) reg (0x4c) = kUfsIacrResetWord; }
  uint32_t doorbell () { return reg (0x58); }
  void enable (uint32_t ie) { reg (0x24) = ie; sim.enables.push_back (ie); m.events.push_back ("ie=" + hex (ie)); }
  uint64_t now () { return m.now; }
  void completed (unsigned entry)
  {
    assert (gEntrySlot[entry] >= 0);
    sim.announced.push_back (entry);
    __atomic_add_fetch (&gSlotGen[gEntrySlot[entry]], 1, __ATOMIC_RELEASE);
  }
  void uicDone ()   // the UCCS announce (k11-ufs-irq): the UIC waiter's sleep ends
  {
    ++sim.uicWakes;
    __atomic_add_fetch (&gUicGen, 1U, __ATOMIC_RELEASE);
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
  // auto's lead nap: the model's time passes until the entry is announced or the nap ends.
  void nap (unsigned entry, uint32_t seen, uint64_t ticks)
  {
    ++sim.naps;
    const unsigned slot = unsigned (gEntrySlot[entry]);
    for (uint64_t waited = 0; waited < ticks && gSlotGen[slot] == seen; ++waited) IODelay (1);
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
  ufsIrqWait (port, gIrq, gSlotGeom[slot].entry, seen, started, bytes, slept, hostCommandsWaited ());
}

// RootQueue.h's UIC completion wait on the model (k11-ufs-irq, the port of NativeUfs.cpp's hostWaitUic): with the mode on
// the waiter sleeps in model time until the handler's UCCS announce kicks gUicGen (one UIC command at a time, so the first
// announce after hostUicSeen is this command's; the register keeps its bit where the mode never acknowledged it), the poll
// of before otherwise. The line reaches the handler on every settle (an IODelay or a clock read).
static uint32_t hostUicSeen (void) { return __atomic_load_n (&gUicGen, __ATOMIC_ACQUIRE); }
static bool hostWaitUic (uint32_t seen, unsigned timeoutMs)
{
  for (uint64_t waited = 0; waited < uint64_t (timeoutMs) * 1000;) {
    if ((reg (0x20) & (1U << 10)) || hostUicSeen () != seen) return true;
    if (!ufsIrqOn (gIrq)) {
      ++sim.uicPolls;
      IODelay (2);
      waited += 2;
      continue;
    }
    ++sim.uicBlocks;
    for (; waited < uint64_t (timeoutMs) * 1000; ++waited) {
      if ((reg (0x20) & (1U << 10)) || hostUicSeen () != seen) break;
      IODelay (1);
      if (hostUicSeen () != seen) break;   // woken by the announce
    }
  }
  return (reg (0x20) & (1U << 10)) != 0 || hostUicSeen () != seen;
}

// ufs-qos: the wait hooks with CpuQos.h against a model of the kernel's latency hold and a timer in model time.
#include "../CpuQos.h"
struct QosModel {
  int held = -1;                      // the kernel's slot
  unsigned holds = 0, releases = 0, arms = 0;
  uint64_t due = 0;                   // the armed timer's deadline (0: none)
  bool wanted = true;
  std::vector<uint32_t> limits;       // every hold's limit
};
static QosModel qm;
static UfsQos gQos;
struct TestQosPort {
  uint64_t now () { return m.now; }
  uint64_t ticks (uint32_t us) { return us; }
  int hold (uint32_t us) { assert (qm.held < 0); qm.limits.push_back (us); ++qm.holds; return qm.held = 3; }
  void release (int h) { assert (h == qm.held); qm.held = -1; ++qm.releases; }
  bool wanted () { return qm.wanted; }
  void arm (uint64_t delay) { ++qm.arms; qm.due = m.now + delay; }
  void lock () {}
  void unlock () {}
};
static void qosTick ()   // the timer fires when due
{
  if (qm.due && m.now >= qm.due) { qm.due = 0; TestQosPort port; ufsQosTimer (port, gQos); }
}
static void hostWaitBegin () { TestQosPort port; ufsQosBegin (port, gQos); }
static void hostWaitEnd (uint32_t bytes, uint64_t waited, uint64_t slept) { TestQosPort port; ufsQosEnd (port, gQos); ufsIrqObserve (gIrq, bytes, waited, slept, hostCommandsWaited ()); }

static bool entryAnnounces (unsigned entry)
{
  return (*reinterpret_cast<const uint32_t *> (m.device.data () + ufsSlotUtrdOffset (entry / 2)) >> 24) & 1;
}
// ufs-iacr: with the aggregation active the controller raises UTRCS for the completions of entries WITHOUT the I bit too
// (the batch: IACTH completions or the IATOVAL timer, whichever first — here the batch is one completion and the timer is
// instantaneous). Without it only the I bit does.
static bool entryInterrupts (unsigned entry)
{
  return entryAnnounces (entry) || gUfsIacrActive;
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
    if (entryInterrupts (p.entry)) reg (0x20) |= 1;
  }
  if (sim.fatalAt && m.now >= sim.fatalAt) { sim.fatalAt = 0; reg (0x20) |= 0x20000; }
  if (sim.uicDue && m.now >= sim.uicDue) { sim.uicDue = 0; reg (0x20) |= 1U << 10; }   // the deferred UIC completion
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
    } else if (completed && entryInterrupts (entry)) {
      reg (0x20) |= 1;
    }
    settle ();
    return 0;
  }
  if (op == 1 && address == 0x90 && sim.uicLatency) {   // a UIC command the model does not complete at once
    const uint64_t result = io (op, address, value, bytes);
    if (reg (0x20) & (1U << 10)) {
      reg (0x20) &= ~(1U << 10);                        // deferred: UCCS when the controller's time for it has come
      sim.uicDue = m.now + sim.uicLatency;
    }
    settle ();
    return result;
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
  gQos = UfsQos {};
  qm = QosModel {};
  gUicGen = 0;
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

// k11-ufs-irq: the UIC commands (DME_GET through RootQueue.h's hostLinkCommand) wait on the same line: the handler
// acknowledges IS.UCCS, announces the command (counted in stats.uic, never in the proof's acks) and the waiter wakes at the
// completion, zero poll reads; a UTP command beside it wakes at its own announce. With native-ufs-irq=0 the UIC wait is the
// bounded poll of before (and the mode never arms), and a UIC command whose interrupt never comes still ends at its bounded
// deadline, the link command refused, the mode and its IE untouched (the UTP misses rule is its own).
static void uicCompletesByInterrupt ()
{
  const char *why = nullptr;
  // The UTP completion 2 ms after submit: woken by the announce, no poll read between.
  start (true);
  sim.latency = [] (unsigned) { return 2000; };
  const uint64_t t0 = m.now;
  assert (hostNop () == 0);
  assert (m.now - t0 >= 2000 && m.now - t0 < 4000);
  assert (sim.spins == 0 && gIrq.stats.polls == 0 && gIrq.stats.wokeIrq == 1 && gIrq.stats.misses == 0);
  // The UIC command 5 ms after submit: woken by its UCCS announce on the same line.
  start (true);
  sim.uicLatency = 5000;
  const uint64_t t1 = m.now;
  assert (hostLinkCommand (0x01, 0x00410000, &why) && !why);
  assert (m.now - t1 >= 5000 && m.now - t1 < 6000);
  assert (sim.uicBlocks == 1 && sim.uicPolls == 0 && sim.uicWakes == 1);
  assert (gIrq.stats.entries == 1 && gIrq.stats.uic == 1 && gIrq.stats.acks == 0 && gIrq.stats.strays == 0);
  assert (ufsIrqState (gIrq) == kUfsIrqOn && reg (0x24) == kUfsIrqSources);
  // The mode the layers above read (native_ufs_irq_active): NativeRamBlock admits the full depth while completions sleep
  // (ConcurrentDirect's directOpenStages, NativeRamBlock/Test/depth.cpp) and the polling depth while they do not.
  assert (hostInterruptMode ());
  // native-ufs-irq=0 (the A/B fallback): the mode never arms; the UIC wait is the bounded poll of before.
  start (false);
  sim.uicLatency = 300;
  assert (hostLinkCommand (0x01, 0x00410000, &why) && !why);
  assert (sim.uicPolls > 0 && sim.uicBlocks == 0 && sim.uicWakes == 0 && gIrq.stats.uic == 0);
  assert (ufsIrqState (gIrq) == kUfsIrqNever && reg (0x24) == 0 && !hostInterruptMode ());
  // The UIC interrupt never comes: the waiter ends at its bounded deadline (100 ms), the link command is refused, the mode
  // still on (no miss counted: the UIC path keeps the bounded-timeout fallback).
  start (true);
  sim.uicLatency = 250000;
  const uint64_t t2 = m.now;
  assert (!hostLinkCommand (0x01, 0x00410000, &why) && why);
  assert (m.now - t2 >= 100000 && m.now - t2 < 110000);
  assert (sim.uicBlocks == 1 && sim.uicWakes == 0 && gIrq.stats.uic == 0 && gIrq.stats.misses == 0);
  assert (ufsIrqState (gIrq) == kUfsIrqOn && reg (0x24) == kUfsIrqSources && !gHost.poisoned);
  puts ("PASS: the UIC command on the completion line: a UTP command 2 ms late and a UIC command 5 ms late are both woken by "
        "their announce with zero poll reads (UCCS counted apart from the UTP acks); native-ufs-irq=0 keeps the UIC wait the "
        "bounded poll; a UIC interrupt that never comes ends at the 100 ms bound with the mode untouched");
}

// ufs-iacr: every handled UTRCS batch resets the aggregation counter and timer before the doorbell is read (Linux
// ufshcd_reset_intr_aggr's word, IAEN kept set); a stray or UCCS-only entry does not; the register is written only while
// the aggregation is active (native-ufs-iacr=1 and the parameters verified) and stays untouched at the default and after
// a fallback.
static void aggrResetBatches ()
{
  const UfsIrqStats &s = gIrq.stats;
  // The default (the switch off): counted, 0x4c untouched.
  start (true);
  sim.latency = [] (unsigned) { return 300; };
  assert (hostNop () == 0 && s.acks == 1 && sim.aggrResets == 1 && reg (0x4c) == 0);
  // Armed and active: the exact reset word. A duplicate handler entry (a stray) adds no reset.
  start (true);
  gUfsIacrActive = true;
  sim.latency = [] (unsigned) { return 300; };
  sim.duplicates = 1;
  assert (hostNop () == 0 && s.entries == 2 && s.acks == 1 && s.strays == 1 && sim.aggrResets == 1 &&
          reg (0x4c) == kUfsIacrResetWord && kUfsIacrResetWord == 0x80010000U);
  // A UCCS-only entry (a UIC command, no UTP completion) adds no reset either; the next UTP batch does.
  sim.duplicates = 0;
  sim.uicLatency = 300;
  const char *why = nullptr;
  assert (hostLinkCommand (0x01, 0x00410000, &why) && !why && s.uic == 1 && s.acks == 1 && sim.aggrResets == 1);
  sim.latency = [] (unsigned) { return 300; };
  assert (hostNop () == 0 && s.acks == 2 && sim.aggrResets == 2 && reg (0x4c) == kUfsIacrResetWord);
  // Fallen back: the write stays away (it carries IAEN and would re-enable the aggregation) — the handler still counts
  // its per-batch reset call, but the register is untouched.
  gUfsIacrActive = false;
  assert (hostNop () == 0 && s.acks == 3 && sim.aggrResets == 3 && reg (0x4c) == kUfsIacrResetWord);
  gUfsIacr = false;
  puts ("PASS: ufs-iacr: the aggregation counter and timer reset once per handled UTRCS batch (Linux ufshcd_reset_intr_aggr's "
        "0x80010000, before the doorbell read), never for a stray or a UCCS-only entry; nothing written at the default or "
        "after a fallback");
}

// ufs-iacr (Codex P1): with the aggregation active a SCSI entry carries NO I bit — the I bit fires UTRCS at once and
// would bypass UTRIACR's coalescing — while the announce bookkeeping still completes it (the model raises UTRCS for the
// batch: entryInterrupts above). Admin commands (NOP OUT, query) keep the I bit, as does every command once the
// aggregation is off or fell back.
static void aggregatedCommands ()
{
  const auto iBit = [&] (unsigned slot) { return entryAnnounces (unsigned (gSlotGeom[slot].entry)); };
  uint8_t tur[6] = {};
  uint64_t deadline;
  uint32_t scsi;
  // Aggregation off (the default): every entry keeps its I bit.
  start (true);
  sim.latency = [] (unsigned) { return 300; };
  assert (hostScsiIssue (ufsSlot (1), 0, tur, 6, 0, 0, 200000, &deadline, &scsi) == 0);
  assert (iBit (1));
  assert (hostScsiAwait (ufsSlot (1), 0, 0, 0, deadline, &scsi) == 0);
  // Active: the SCSI entry has no I bit, its batch's UTRCS announces it still (woken, not timed out), and a slot used
  // again (the announce forgotten) gets no I bit either.
  start (true);
  gUfsIacr = gUfsIacrActive = true;
  sim.latency = [] (unsigned) { return 300; };
  const unsigned before = unsigned (gIrq.stats.wokeIrq);
  assert (hostScsiIssue (ufsSlot (1), 0, tur, 6, 0, 0, 200000, &deadline, &scsi) == 0 && !iBit (1));
  assert (hostScsiAwait (ufsSlot (1), 0, 0, 0, deadline, &scsi) == 0 && !gHost.poisoned);
  assert (gIrq.stats.wokeIrq == before + 1 && gIrq.stats.wokeTimeout == 0 && gIrq.stats.misses == 0);
  assert (hostScsiIssue (ufsSlot (1), 0, tur, 6, 0, 0, 200000, &deadline, &scsi) == 0 && !iBit (1));
  assert (hostScsiAwait (ufsSlot (1), 0, 0, 0, deadline, &scsi) == 0 && gIrq.stats.misses == 0);
  // The admin commands keep the I bit: NOP OUT, then a query (both on slot 0).
  assert (hostNop () == 0 && iBit (0));
  uint32_t value = 0;
  assert (hostQueryRead (3, 2, &value) == kIOReturnSuccess && value == 0x11 && iBit (0));
  // Fallen back: the SCSI entries carry the I bit again (immediate UTRCS per completion, as qualified).
  gUfsIacrActive = false;
  assert (hostScsiIssue (ufsSlot (2), 0, tur, 6, 0, 0, 200000, &deadline, &scsi) == 0 && iBit (2));
  assert (hostScsiAwait (ufsSlot (2), 0, 0, 0, deadline, &scsi) == 0);
  assert (!gHost.poisoned);
  gUfsIacr = gUfsIacrActive = false;
  puts ("PASS: ufs-iacr UTRD.I: an active aggregation clears the SCSI entries' I bit (their batch still announces them, "
        "zero misses, slots reused announced again), NOP OUT and query keep theirs, aggregation off or fallen back sets "
        "it on every entry again");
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

// native-ufs-irq-spin=auto (ufs-qos rule, CompletionIrq.h ufsIrqAutoBudget): a small command spins up to its expected service time
// (5/4 of the measured average plus a margin, capped) and then sleeps; large commands, waits with more than autoInflight commands in
// flight and waits past the spinner cap sleep at once; with a lead the wait naps on a precise timer first.
static void autoSpin ()
{
  std::vector<uint8_t> buffer (131072);
  auto arm = [] (uint64_t service, uint64_t latency) {
    start (true);
    sim.latency = [latency] (unsigned) { return latency; };
    gIrq.autoSpin = true;
    gIrq.autoCapTicks = 150; gIrq.autoInitTicks = 80; gIrq.autoMarginTicks = 8;
    gIrq.autoBytes = 16384; gIrq.autoInflight = 2;
    gIrq.smallEwma = service;
  };
  // The budget itself.
  arm (0, 40);
  uint64_t expected = 0;
  assert (ufsIrqAutoBudget (gIrq, 4096, 1, &expected) == 128 && expected == 80);          // nothing measured: 80 * 3/2 + 8
  gIrq.smallEwma = 40;
  assert (ufsIrqAutoBudget (gIrq, 4096, 2, &expected) == 68 && expected == 40);
  gIrq.smallEwma = 200;
  assert (ufsIrqAutoBudget (gIrq, 16384, 1, &expected) == 150);                           // capped
  assert (ufsIrqAutoBudget (gIrq, 16385, 1, &expected) == 0 && ufsIrqAutoBudget (gIrq, 0, 1, &expected) == 0);
  assert (ufsIrqAutoBudget (gIrq, 4096, 3, &expected) == 0);                              // more than autoInflight in flight
  // A 4 KiB read of 40 us with its service time known spins to its completion: no sleep; the sample keeps the average near 40.
  unsigned spun = 0;
  for (unsigned k = 0; k < 64; ++k) {
    arm (40, 40);
    assert (hostRead4k (0, 40 + k, 1, buffer.data ()) == 0);
    if (!sim.blocks && sim.spins) ++spun;
    assert (gIrq.smallEwma >= 38 && gIrq.smallEwma <= 50);
  }
  assert (spun == 64);
  // Nothing measured yet: the first read spins up to the initial budget; its sample (40) is the average from then on.
  arm (0, 40);
  assert (hostRead4k (0, 9, 1, buffer.data ()) == 0);
  assert (sim.blocks == 0 && sim.spins > 0 && gIrq.smallEwma >= 30 && gIrq.smallEwma <= 50);
  // A read slower than its budget: spins to the budget, then sleeps; its sample is clipped to the cap.
  arm (40, 300);
  assert (hostRead4k (0, 10, 1, buffer.data ()) == 0 && sim.blocks == 1 && sim.spins > 10);
  assert (gIrq.smallEwma > 40 && gIrq.smallEwma <= 40 + (150 - 40) / 8 + 1 && gIrq.stats.autoSleeps >= 1);
  // A 128 KiB read sleeps at once without the alone class.
  arm (40, 300);
  assert (hostRead4k (0, 200, 32, buffer.data ()) == 0 && sim.blocks == 1 && sim.spins == 0);
  // ufs-defaults: the alone class. A 128 KiB read that is the only command waited for (a page-in) spins to 3/2 of its own service
  // time; with two other commands waited for it sleeps; a detached (pipelined, uncollected) command does not count.
  auto alone = [&] (uint64_t latency) {
    arm (40, latency);
    gIrq.autoAloneBytes = 131072; gIrq.autoAloneCapTicks = 300; gIrq.autoAloneInitTicks = 200;
  };
  alone (120);
  assert (ufsIrqAutoBudget (gIrq, 131072, 1, &expected) == 300 && expected == 200);       // nothing measured: 200 * 3/2 + 8, capped
  assert (ufsIrqAutoBudget (gIrq, 131072, 2, &expected) == 0 && ufsIrqAutoBudget (gIrq, 131073, 1, &expected) == 0);
  assert (hostRead4k (0, 201, 32, buffer.data ()) == 0 && sim.blocks == 0 && sim.spins > 0);
  assert (gIrq.aloneEwma >= 110 && gIrq.aloneEwma <= 125 && gIrq.smallEwma == 40);
  {
    alone (120);
    uint8_t tur[6] = {};
    uint64_t deadline[2];
    uint32_t scsi[2];
    for (unsigned k = 0; k < 2; ++k) assert (hostScsiIssue (ufsSlot (10 + k), 0, tur, 6, 0, 0, 200000, &deadline[k], &scsi[k]) == 0);
    assert (hostRead4k (0, 202, 32, buffer.data ()) == 0 && sim.blocks == 1 && sim.spins == 0);   // three waited for: sleeps
    for (unsigned k = 0; k < 2; ++k) assert (hostScsiAwait (ufsSlot (10 + k), 0, 0, 0, deadline[k], &scsi[k]) == 0);
    alone (120);
    assert (hostScsiIssue (ufsSlot (10), 0, tur, 6, 0, 0, 200000, &deadline[0], &scsi[0]) == 0);
    gDetached |= ufsSlot (10).bit;                                                           // a pipelined write's command
    assert (hostCommandsWaited () == 0 && hostRead4k (0, 203, 32, buffer.data ()) == 0 && sim.blocks == 0 && sim.spins > 0);
    gDetached = 0;
    assert (hostScsiAwait (ufsSlot (10), 0, 0, 0, deadline[0], &scsi[0]) == 0);
  }
  // Three commands in flight (two TEST UNIT READYs pending on other slots): the small read sleeps (auto_deep), nothing spins.
  arm (40, 40);
  {
    uint8_t tur[6] = {};
    uint64_t deadline[2];
    uint32_t scsi[2];
    for (unsigned k = 0; k < 2; ++k) assert (hostScsiIssue (ufsSlot (10 + k), 0, tur, 6, 0, 0, 200000, &deadline[k], &scsi[k]) == 0);
    bool pooled;
    const UfsSlot slot = hostSlotTake (&pooled);
    uint8_t cdb[10] = { 0x28, 0, 0, 0, 0, 77, 0, 0, 1, 0 };
    uint32_t status = 0;
    assert (hostScsiDir (slot, 0, cdb, 10, 2, 4096, 200000, &status) == 0 && sim.spins == 0 && sim.blocks == 1);
    hostSlotGive (slot, pooled);
    assert (gIrq.stats.autoDeep >= 1);
    for (unsigned k = 0; k < 2; ++k) assert (hostScsiAwait (ufsSlot (10 + k), 0, 0, 0, deadline[k], &scsi[k]) == 0);
  }
  // Two waits already spinning: a third sleeps instead (counted), and the spinner count is back where it was.
  arm (40, 40);
  gIrq.spinning = kUfsIrqSpinners;
  assert (hostRead4k (0, 300, 1, buffer.data ()) == 0 && sim.spins == 0 && sim.blocks == 1);
  assert (gIrq.stats.autoCapped >= 1 && gIrq.spinning == kUfsIrqSpinners);
  // The lead: with 100 expected and a lead of 20 the wait naps once to about 80, then spins the rest: few polls, no sleep.
  arm (100, 100);
  gIrq.autoLeadTicks = 20;
  assert (hostRead4k (0, 301, 1, buffer.data ()) == 0 && sim.naps == 1 && sim.blocks == 0 && sim.spins > 0 && sim.spins < 20);
  assert (gIrq.stats.autoNaps == 1);
  // A completion inside the nap ends it at once (the announce): no extra wait.
  arm (100, 30);
  gIrq.autoLeadTicks = 20;
  const uint64_t t0 = m.now;
  assert (hostRead4k (0, 302, 1, buffer.data ()) == 0 && sim.naps == 1 && sim.blocks == 0 && m.now - t0 < 60);
  // The mode off (lost interrupts, or never proven): every wait polls, whatever auto says.
  arm (40, 300);
  gIrq.lost = true;
  { TestIrqPort port = { 0 }; assert (!ufsIrqApply (port, gIrq)); }
  assert (hostRead4k (0, 303, 1, buffer.data ()) == 0 && sim.blocks == 0 && sim.spins > 80 && gIrq.stats.sleeps == 0);
  // The counters' line names the mode, the average and the knobs.
  arm (40, 40);
  char line[1024];
  ufsIrqFormat (gIrq, line, sizeof (line), 0, 0, 0, [] (uint64_t ticks) { return ticks; });
  assert (std::string (line).find (" auto=1 ") != std::string::npos && std::string (line).find (" small_ewma_us=40 ") != std::string::npos);
  assert (std::string (line).find (" auto_bytes=16384 auto_inflight=2 auto_lead_us=0 ") != std::string::npos);
  assert (std::string (line).find (" auto_alone_bytes=0 alone_ewma_us=0") != std::string::npos);
  printf ("PASS: native-ufs-irq-spin=auto: a 4 KiB read spins to its measured service time (64 of 64 without a sleep), a slower one "
          "spins to its budget then sleeps (sample clipped), 128 KiB alone spins (not with others waited for; a detached command does not count), QD>2 sleeps, at most %u spinners, the lead naps then "
          "spins, polling with the mode off\n", kUfsIrqSpinners);
}

// The CPU latency hold (CpuQos.h) through the wait hooks: off by default; taken at the first wait, kept while waits come within the
// linger, released by the timer after it, not taken while the waits cannot sleep, released at once by the switch and a sleep.
static void cpuQos ()
{
  start (true);
  sim.latency = [] (unsigned) { return 50; };
  assert (hostNop () == 0 && qm.holds == 0);                                       // limit 0: off
  start (true);
  sim.latency = [] (unsigned) { return 50; };
  gQos.limitUs = 44;
  assert (hostNop () == 0 && qm.holds == 1 && qm.limits[0] == 44 && qm.held >= 0 && gQos.waits == 0 && qm.due);
  for (unsigned k = 0; k < 20; ++k) { assert (hostNop () == 0); m.now += 2000; qosTick (); }   // every 2 ms: kept
  assert (qm.holds == 1 && qm.releases == 0 && qm.held >= 0);
  m.now += 10000; qosTick ();                                                       // 10 ms without a wait: released
  assert (qm.releases == 1 && qm.held < 0 && !qm.due && gQos.releases == 1);
  assert (hostNop () == 0 && qm.holds == 2);                                        // taken again by the next wait
  // A timer that finds a wait in progress keeps the hold (the next end re-arms).
  gQos.waits = 1; m.now += 20000; qosTick (); assert (qm.held >= 0); gQos.waits = 0;
  // The waits cannot sleep (polling): not taken.
  start (true);
  sim.latency = [] (unsigned) { return 50; };
  gQos.limitUs = 44; qm.wanted = false;
  assert (hostNop () == 0 && qm.holds == 0);
  // The switch: off releases at once; on again takes it at the next wait. A system sleep releases it.
  start (true);
  sim.latency = [] (unsigned) { return 50; };
  gQos.limitUs = 44;
  assert (hostNop () == 0 && qm.held >= 0);
  { TestQosPort port; ufsQosSet (port, gQos, 0, 0); }
  assert (qm.held < 0 && hostNop () == 0 && qm.holds == 1);
  { TestQosPort port; ufsQosSet (port, gQos, 60, 5000); }
  assert (hostNop () == 0 && qm.holds == 2 && qm.limits[1] == 60 && gQos.lingerUs == 5000);
  { TestQosPort port; ufsQosQuiesce (port, gQos); }
  assert (qm.held < 0 && qm.releases == 2);
  puts ("PASS: CPU latency hold: off by default, taken at the first wait, kept within the linger, released 10 ms after the last wait, "
        "not taken while waits poll, switched off and on live, released by a system sleep");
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
  uicCompletesByInterrupt ();
  aggrResetBatches ();
  aggregatedCommands ();
  power ();
  counters ();
  waitAccounting ();
  autoSpin ();
  cpuQos ();
  return 0;
}
