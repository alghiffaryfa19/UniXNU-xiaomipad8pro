// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "UfsModel.h"

using Events = std::vector<std::string>;
static uint8_t data[4096];
static UfsSlot pending;
static bool gaveBack;

// The drain's first sleep lets a previously admitted write finish on its slot.
// A later submission, including one eligible for the spare lane, must fail.
static uint64_t finishWrite (unsigned op, uint64_t address, uint64_t value, void *bytes)
{
  if (op == 5 && !gaveBack && hostShuttingDown ()) {
    gaveBack = true;
    UfsSlot spare;
    assert (!hostSlotTryTake (&spare));
    assert (hostWrite4k (0, 100, 1, data) != kIOReturnSuccess);
    uint8_t write[10] = { 0x2a, 0, 0, 0, 0, 100, 0, 0, 1, 0 };
    uint32_t scsi;
    assert (hostScsiDir (pending, 0, write, 10, 1, 4096, 10000, &scsi) == kIOReturnSuccess);
    hostSlotGive (pending, true);
  }
  return io (op, address, value, bytes);
}

int main ()
{
  reset ();
  assert (hostStoreOpen (100, 64));
  bool pooled;
  pending = hostSlotTake (&pooled);
  assert (pooled);
  callback = finishWrite;
  hostShutdown (true);
  hostShutdown (true);       // repeated notifications share the terminal fence
  assert (haltSyncIssued == 1 && haltSyncDone == 1);
  assert (gShutdownFinished && gaveBack && !gSlotTaken && m.syncs == 1 && m.resets == 0);
  assert (hostWrite4k (0, 100, 1, data) != kIOReturnSuccess && hostSyncCache () != kIOReturnSuccess);
  m.events.push_back ("reset");
  assert ((m.events == Events {"write", "sync", "power-down", "uic17", "reset"}));
  puts ("PASS: admitted write completes before exactly one sync, SSU and Hibern8; closed to late writes, spare takes and duplicate calls");

  for (Fault f : {Fault::SyncTimeout, Fault::SyncCheck, Fault::Busy, Fault::PowerDownTimeout, Fault::EnterTimeout}) {
    reset (f);
    haltSyncIssued = haltSyncDone = 0;
    gRecover.mode = kRecoverAlways;
    m.busyLeft = 1;
    hostShutdown (true);
    assert (gShutdownFinished && m.syncs == 1 && !m.resets && m.now < 3200000);
    assert (haltSyncIssued == 1 && haltSyncDone == (f == Fault::PowerDownTimeout || f == Fault::EnterTimeout));
    if (f == Fault::PowerDownTimeout) assert ((m.events == Events {"sync", "power-down"}));
    else if (f == Fault::EnterTimeout) assert ((m.events == Events {"sync", "power-down", "uic17"}));
    else assert ((m.events == Events {"sync"}));
    assert (linesContain ("proceeding to reset/power-off"));
    assert (gPowerLines.size () == (f == Fault::PowerDownTimeout ? 3U : f == Fault::EnterTimeout ? 4U : 2U));
  }
  puts ("PASS: sync timeout, CHECK CONDITION, BUSY, SSU timeout and link timeout return without retry or recovery");

  reset ();
  pending = hostSlotTake (&pooled);
  hostShutdown (true);
  assert (gShutdownFinished && m.events.empty () && linesContain ("drain timed out") && m.now < 760000);
  hostSlotGive (pending, pooled);
  reset ();
  gHostPanic = true;
  hostShutdown (true);
  assert (!hostShuttingDown () && m.writes == 0);
  gHostPanic = false;
  hostShutdown (false);      // interrupt, masked, nonpreemptible or kernel panic
  assert (!hostShuttingDown () && m.writes == 0);
  puts ("PASS: stuck write abandons flush at the drain deadline; panic and unsafe context touch no registers");

  reset ();
  assert (hostStoreOpen (100, 64) && hostSuspend ());
  assert (hostResume () && !hostShuttingDown () && m.syncs == 1 && m.nops == 1);
  assert (hostWrite4k (0, 100, 1, data) == kIOReturnSuccess);
  puts ("PASS: suspend and wake leave admission open and the terminal fence unused");
}
