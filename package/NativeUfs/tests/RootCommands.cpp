// SPDX-License-Identifier: BSD-2-Clause-Patent
// The production command, slot and queue path against the fault model (UfsModel.h): ShengUfs b11de87's tests/RootCommands.cpp (the
// command path, the slots, quarantine) and UniXNU-Odin3 6d58c09's SM8750 link tests (MCQ guard, auto-hibernate off, Hibern8 exit,
// aggregation off), unchanged in what they assert. UniXNU-piano: the same tests now run with the queue hold compiled in and
// RootQueue.h's hostLinkCommand taking DME_HIBERNATE_ENTER too, which must change nothing here (native-ufs-suspend=0 is today's).
#include "UfsModel.h"

static void checkWriteCacheMaintenance (bool direct, bool fua, Fault fault)
{
  reset (fault);
  uint8_t *stage = memory + ufsSlotDataOffset (2);
  if (direct) gTestDmaStage = stage;
  const uint32_t bytes = direct ? 4096 : kDataMax;
  const uint64_t payload = gHost.phys + ufsSlotDataOffset (direct ? 2 : 0);
  unsigned cleans = 0, invalidates = 0, responses = 0;
  m.onCache = [&] (bool clean, uint64_t address, uint64_t length) {
    if (address == payload) {
      assert (length == bytes);
      if (clean) {
        assert (m.doorbells == cleans);
        ++cleans;
      } else {
        ++invalidates;
      }
    }
    if (!clean && address == gHost.phys + ufsSlotUcdOffset (0)) {
      assert (length == kPrdtOffset && m.doorbells > responses);
      ++responses;
    }
  };
  const bool retry = fault == Fault::Busy || fault == Fault::TaskSetFull;
  if (retry) m.busyLeft = 1;
  assert (hostStoreOpen (100, 64));
  for (uint32_t i = 0; i < bytes; ++i) stage[i] = uint8_t (i / 64 + i);
  const std::vector<uint8_t> expected (stage, stage + bytes);
  bool live = true;
  const IOReturn status = hostWrite4k (0, 100, bytes / 4096, stage, fua, &live);
  const bool outstanding = fault == Fault::Timeout || fault == Fault::Fatal || fault == Fault::StuckWithReply;
  assert ((status == kIOReturnSuccess) == (fault == Fault::None || retry));
  assert (live == (direct && outstanding));
  assert (cleans == (retry ? 2U : 1U) && m.doorbells == cleans);
  assert (invalidates == 0 && responses == (outstanding ? 0 : cleans));
  assert (m.device[ufsSlotUcdOffset (0) + 17] == (fua ? 8 : 0));
  assert (std::equal (expected.begin (), expected.end (), stage));
  if (!outstanding) assert (m.written == expected);
}

static void checkReadCacheMaintenance (bool direct, Fault fault)
{
  reset (fault);
  auto *stage = memory + ufsSlotDataOffset (2);
  if (direct) gTestDmaStage = stage;
  memset (stage, 0xa5, 4096);
  const uint64_t payload = gHost.phys + ufsSlotDataOffset (direct ? 2 : 0);
  unsigned cleans = 0, invalidates = 0, responses = 0;
  m.onCache = [&] (bool clean, uint64_t address, uint64_t length) {
    if (!clean && address == gHost.phys + ufsSlotUcdOffset (0)) ++responses;
    if (address != payload) return;
    assert (length == 4096);
    if (clean) assert (m.doorbells == cleans++);
    else assert (m.doorbells == ++invalidates && responses == invalidates);
  };
  const bool retry = fault == Fault::Busy || fault == Fault::TaskSetFull;
  if (retry) m.busyLeft = 1;
  bool live = true;
  const auto status = hostRead4k (0, 1, 1, stage, &live);
  const bool complete = fault != Fault::Timeout && fault != Fault::Fatal && fault != Fault::StuckWithReply;
  const bool success = fault == Fault::None || retry;
  assert ((status == kIOReturnSuccess) == success);
  assert (live == (direct && !complete));
  assert (cleans == (retry ? 2U : 1U) && m.doorbells == cleans);
  assert (invalidates == (complete ? cleans : 0) && responses == invalidates);
  const uint8_t byte = success || (direct && complete) ? 0x7b : 0xa5;
  assert (std::all_of (stage, stage + 4096, [byte] (uint8_t x) { return x == byte; }));
}

int main ()
{
  reset ();
  assert (hostNop () == 0);
  uint32_t value = 0;
  assert (hostQueryRead (3, 2, &value) == 0 && value == 0x11);
  std::array<uint8_t, 131072> out;
  assert (hostRead4k (0, 1, 32, out.data ()) == 0);
  assert (std::all_of (out.begin (), out.end (), [] (uint8_t x) { return x == 0x7b; }));
  assert (*reinterpret_cast<uint32_t *> (m.device.data () + 20) == 8);
  assert (*reinterpret_cast<uint32_t *> (m.device.data () + 4096 + 1024 + 4) == 8);
  assert (hostRead4k (0, 0xffffffffULL, 1, out.data ()) == 0);   // the last READ(10) LBA is valid
  auto oldWrites = m.writes;
  assert (hostRead4k (0, 0xffffffffULL, 2, out.data ()) == kIOReturnBadArgument && m.writes == oldWrites);
  for (Fault f : { Fault::Empty, Fault::Type, Fault::Tag, Fault::Lun, Fault::Residual, Fault::Underflow, Fault::Oversize,
                   Fault::SenseLength, Fault::Timeout, Fault::Fatal }) {
    reset (f);
    out.fill (0xa5);
    assert (hostRead4k (0, 1, 1, out.data ()) != 0);
    assert (std::all_of (out.begin (), out.end (), [] (uint8_t x) { return x == 0xa5; }));
    assertQuarantined ();
  }
  reset (Fault::Query);
  value = 0xabcdef;
  assert (hostQueryRead (3, 2, &value) != 0 && value == 0xabcdef);
  assertQuarantined ();
  reset (Fault::CheckCondition);
  out.fill (0xa5);
  assert (hostRead4k (0, 1, 1, out.data ()) == kIOReturnNotReady);
  assert (!gHost.poisoned && gRootDiagnostic.sense == 0x062900);
  assert (out[0] == 0xa5);
  m.fault = Fault::None;
  assert (hostRead4k (0, 1, 1, out.data ()) == 0);
  reset ();
  uint8_t cdb[17] = {};
  uint32_t scsi;
  assert (ufs_test_scsi (0, cdb, 17, false, 0, &scsi) == kIOReturnBadArgument);
  assert (ufs_test_scsi (0, cdb, 6, true, kDataMax + 4, &scsi) == kIOReturnBadArgument);
  assert (ufs_test_scsi (0, cdb, 6, false, 4096, &scsi) == kIOReturnBadArgument);   // no writes to media
  assert (m.writes == 0 && m.releases == 0);
  // Odin3: the MCQ guard (CAP bit 30 with MCQ enabled refuses the takeover; ESI alone does not).
  reset (); reg (0x00) = 0x40000000; reg (0x300) = 1; assert (!ufs_test_stop_queue () && m.writes == 0);
  reset (); reg (0x00) = 0x40000000; reg (0x300) = 2; assert (ufs_test_stop_queue ());
  reset (); reg (0x00) = 0x40000000; reg (0x300) = 0; assert (ufs_test_stop_queue ());
  for (unsigned offset : { 0x58U, 0x78U }) {
    reset ();
    reg (offset) = 1;
    assert (!ufs_test_stop_queue () && m.writes == 0);
  }
  reset (); reg (0x34) = 0; assert (!ufs_test_stop_queue () && m.writes == 0);
  reset (); reg (0x20) = 0x20000;
  assert (!ufs_test_stop_queue () && m.writes == 0);
  assert (hostNop () != 0 && m.writes == 0 && m.releases == 0);
  assertQuarantined ();
  reset (Fault::Stop); assert (!ufs_test_stop_queue () && m.now >= 100000);
  reset (Fault::Start); m.bringUp = true; assert (ufs_test_stop_queue ()); assert (!ufs_test_start_queue ());
  reset (Fault::HighBase); m.bringUp = true; assert (ufs_test_stop_queue ()); assert (!ufs_test_start_queue ());
  reset (); m.bringUp = true; assert (ufs_test_stop_queue () && ufs_test_start_queue ());
  assert (reg (0x50) == 0xcb5e9000 && reg (0x54) == 8);
  // Odin3: the SM8750 link handling before the first command.
  assert (m.getCommands == 1 && m.exitCommands == 0 && gRootDiagnostic.txBefore == 5);
  reset (); m.bringUp = true; m.txState = 1; reg (0x20) = 0x420; reg (0x18) = 0x1501;
  assert (ufs_test_stop_queue () && ufs_test_start_queue ());
  assert (m.getCommands == 2 && m.exitCommands == 1 && m.sleeps == 0);
  assert (gRootDiagnostic.txBefore == 1 && gRootDiagnostic.txAfter == 5);
  assert (gRootDiagnostic.linkAhit == 0x1501 && reg (0x18) == 0);
  m.bringUp = false;
  assert (hostNop () == 0);
  reset (Fault::ExitDelayed); m.bringUp = true; m.txState = 1;
  assert (ufs_test_stop_queue () && ufs_test_start_queue () && m.now >= 250000 && m.sleeps == 0);
  assert (m.exitCommands == 1 && gRootDiagnostic.txAfter == 5);
  for (Fault f : { Fault::UicTimeout, Fault::UicResult, Fault::UicFatal, Fault::ExitTimeout, Fault::ExitStatus, Fault::StillHibern8,
                   Fault::AutoHibernate }) {
    reset (f); m.bringUp = true; m.txState = 1; reg (0x20) = 0x420; reg (0x18) = 0x1501;
    assert (ufs_test_stop_queue () && !ufs_test_start_queue ());
    assert (reg (0x50) == 0 && reg (0x60) == 0 && m.releases == 0 && m.sleeps == 0);
    assert (gRootDiagnostic.result != 0);
    if (f == Fault::UicTimeout || f == Fault::ExitTimeout) assert (m.now >= 100000);
    if (f == Fault::ExitTimeout) assert (m.now >= 500000 && m.now < 500100);
    if (f == Fault::UicFatal) assert (reg (0x20) & 0x20000);
  }
  reset (); m.bringUp = true; assert (ufs_test_stop_queue ()); reg (0x30) &= ~8U;
  assert (!ufs_test_start_queue () && m.getCommands == 0 && m.exitCommands == 0 && m.releases == 0);
  reset (); m.bringUp = true; reg (0x4c) = 0x81001f20;
  assert (ufs_test_stop_queue () && ufs_test_start_queue ());
  assert (gRootDiagnostic.iacrBefore == 0x81001f20);
  assert (!(gRootDiagnostic.iacr & kUtriacrIaen) && !(reg (0x4c) & kUtriacrIaen) && !gUfsIacrActive);   // IAEN 0; the firmware's parameters may remain
  m.bringUp = false;
  assert (hostNop () == 0);
  reset (Fault::Aggregation); m.bringUp = true; reg (0x4c) = 0x81001f20;
  assert (ufs_test_stop_queue () && !ufs_test_start_queue ());
  assert (reg (0x50) == 0 && reg (0x60) == 0 && m.releases == 0);
  // ufs-iacr: the exact UTRIACR words (Linux ufshcd's config INT_AGGR_ENABLE | INT_AGGR_PARAM_WRITE | 31 << 8 |
  // INT_AGGR_DEF_TO 0x02 = 0x81001f02, the 40 us unit making 2 = 80 us; the reset IAEN | CTRST = 0x80010000) written at
  // the takeover when native-ufs-iacr=1. The read-back verifies IAEN and the parameters only — IAPWEN (bit 24) is
  // write-only and reads 0 on real silicon — and a genuine mismatch disables aggregation again and falls back for this
  // boot instead of refusing the takeover (the model keeps the firmware's latched parameters on the disable: 0x1f20).
  assert (kUfsIacrWord == 0x81001f02U && kUfsIacrResetWord == 0x80010000U && kUtriacrIapwen == 0x01000000U &&
          kUfsIacrCthWord == (31U << 8) && kUfsIacrReadback == 0x80001f02U);
  reset (); m.bringUp = true; reg (0x4c) = 0x81001f20;
  gUfsIacr = true;
  gPowerLines.clear ();
  assert (ufs_test_stop_queue () && ufs_test_start_queue ());
  assert (reg (0x4c) == 0x80001f02 && gRootDiagnostic.iacrBefore == 0x81001f20 && gRootDiagnostic.iacr == 0x80001f02);
  assert (gUfsIacrActive && gPowerLines.empty ());               // the parameters stick: active, no notice
  gUfsIacr = false; m.bringUp = false;
  // A genuine mismatch (the enable's write swallowed: IATOVAL reads 0x20, not 0x02) falls back cleanly: aggregation
  // disabled again (IAEN 0 verified), bring-up continues, the boot log says so. Nothing quarantined, nothing refused.
  reset (Fault::AggregationEnable); m.bringUp = true; reg (0x4c) = 0x81001f20;
  gUfsIacr = true;
  gPowerLines.clear ();
  assert (ufs_test_stop_queue () && ufs_test_start_queue ());
  assert (!gUfsIacrActive && !(reg (0x4c) & kUtriacrIaen));
  assert (linesContain ("read-back mismatch") && linesContain ("disabled again"));
  gUfsIacr = false; m.bringUp = false;
  // Even the disable swallowed (the register ignores every UTRIACR write): the boot still goes on in the normal
  // unaggregated IRQ mode (every entry keeps its I bit), the log names the IAEN that stayed set.
  reset (Fault::Aggregation); m.bringUp = true; reg (0x4c) = 0x81001f20;
  gUfsIacr = true;
  gPowerLines.clear ();
  assert (ufs_test_stop_queue () && ufs_test_start_queue ());
  assert (!gUfsIacrActive && (reg (0x4c) & kUtriacrIaen));
  assert (linesContain ("IAEN") && linesContain ("bring-up goes on"));
  assert (hostNop () == 0 && !gHost.poisoned);
  gUfsIacr = false; m.bringUp = false;
  // Command slots: each slot's entry, descriptor, tag and data area; the pool; busy retries; the panic slot; one-slot fallback.
  for (unsigned slot = 0; slot < kRegionSlots; ++slot) {
    reset ();
    uint8_t read10[10] = { 0x28, 0, 0, 0, 0, 1, 0, 0, 1, 0 };
    uint32_t status = 0xffff;
    assert (ufs_test_scsi_slot (slot, 0, read10, 10, 4096, &status) == 0 && status == 0 && m.lastSlot == slot);
    assert (memory[ufsSlotDataOffset (slot)] == uint8_t (0x7b + slot) && memory[ufsSlotDataOffset (slot) + 4095] == uint8_t (0x7b + slot));
  }
  reset ();
  assert (gSlotCount == kRegionSlots && gSlotFree == (1U << (kRegionSlots - 1)) - 1);   // the last slot is the panic's
  assert (ufs_test_slot_take () == 0 && ufs_test_slot_take () == 1);
  assert (hostRead4k (0, 7, 1, out.data ()) == 0 && m.lastSlot == 2 && out[0] == uint8_t (0x7b + 2));   // the first free slot
  assert (gSlotFree == (1U << (kRegionSlots - 1)) - 1 - 3);                                    // given back after the command
  ufs_test_slot_give (0);
  ufs_test_slot_give (1);
  assert (hostStoreOpen (100, 64));
  { std::vector<uint8_t> data (8192, 0x55); assert (hostWrite4k (0, 110, 2, data.data ()) == 0 && m.written == data); }
  assert (hostSyncCache () == 0 && gSlotFree == (1U << (kRegionSlots - 1)) - 1 && m.syncs == 1);
  reset ();
  assert (!hostStoreOpen (UINT32_MAX, 2) && !hostStoreOpen (UINT64_MAX, 1));
  assert (hostStoreOpen (UINT32_MAX, 1));
  assert (hostWrite4k (0, UINT32_MAX, 1, out.data (), true) == kIOReturnSuccess);
  assert (hostWrite4k (0, UINT32_MAX, 2, out.data (), true) == kIOReturnBadArgument && m.doorbells == 1);
  reset ();
  assert (hostSharedOpen ({300, 2}));
  assert (!hostStoreOpen (299, 2) && !hostLogOpen (301, 2));
  assert (hostStoreOpen (100, 64));
  assert (hostWrite4k (0, 300, 1, out.data (), true) == kIOReturnBadArgument);
  assert (hostWrite4k (0, 100, 1, out.data (), true, nullptr, true) == kIOReturnBadArgument);
  assert (hostWrite4k (0, 299, 2, out.data (), true, nullptr, true) == kIOReturnBadArgument);
  assert (hostWrite4k (0, 301, 2, out.data (), true, nullptr, true) == kIOReturnBadArgument && !m.doorbells);
  assert (hostWrite4k (0, 301, 1, out.data (), true, nullptr, true) == kIOReturnSuccess);
  assert (m.device[ufsSlotUcdOffset (0) + 17] == 8 && hostSyncCache () == 0 && m.syncs == 1);
  reset (Fault::Timeout);
  assert (hostSharedOpen ({300, 2}));
  assert (hostWrite4k (0, 300, 1, out.data (), true, nullptr, true) != 0);
  assertQuarantined ();
  assert (hostWrite4k (0, 301, 1, out.data (), true, nullptr, true) == kIOReturnBadArgument && m.doorbells == 1);
  reset (Fault::Busy); m.busyLeft = 3; assert (hostRead4k (0, 1, 1, out.data ()) == 0 && !gHost.poisoned);
  reset (Fault::TaskSetFull); m.busyLeft = 5; assert (hostStoreOpen (100, 64));
  { std::vector<uint8_t> data (4096, 0x66); assert (hostWrite4k (0, 100, 1, data.data ()) == 0 && m.written == data); }
  reset (Fault::Busy); m.busyLeft = 1000; assert (hostRead4k (0, 1, 1, out.data ()) == kIOReturnNotReady && !gHost.poisoned);
  assert (gSlotFree == (1U << (kRegionSlots - 1)) - 1);                                         // a failed command gives its slot back
  reset (); gHostPanic = true; assert (hostRead4k (0, 1, 1, out.data ()) == 0 && m.lastSlot == kRegionSlots - 1);
  assert (gSlotFree == (1U << (kRegionSlots - 1)) - 1);
  reset (); ufs_test_slots (1); assert (gSlotCount == 1 && gSlotFree == 1);
  assert (hostRead4k (0, 1, 1, out.data ()) == 0 && m.lastSlot == 0 && gSlotFree == 1);
  // One-slot fallback: allow an eligible queued Data read to pass a waiting
  // writer at a command boundary, but the next handoff must serve that writer.
  UfsSlotWaiter read2{nullptr, -1, true, false}, read1{&read2, -1, true, false},
                writer{&read1, -1, false, false};
  bool pooled;
  const auto single = hostSlotTake (&pooled);
  gSlotWaitHead = &writer;
  gSlotWaitTail = &read2;
  gSlotPreferred = 2;
  hostSlotGive (single, pooled);
  assert (read1.slot == 0 && writer.slot < 0 && read2.slot < 0);
  ++gSlotsBusy;  // the recipient has resumed from hostSlotTake
  hostSlotGive (single, pooled);
  assert (writer.slot == 0 && read2.slot < 0);
  ++gSlotsBusy;
  hostSlotGive (single, pooled);
  assert (read2.slot == 0 && !gSlotWaitHead && !gSlotWaitTail);
  ++gSlotsBusy;
  hostSlotGive (single, pooled);
  assert (gSlotFree == 1 && !gSlotsBusy && !gSlotPreferred);
  const auto beforePanic = m.doorbells;
  gHostPanic = true; assert (hostRead4k (0, 1, 1, out.data ()) == 0 && m.lastSlot == 0);
  assert (hostRead4k (0, 2, 1, out.data ()) == 0 && m.doorbells == beforePanic + 2);
  reset (); ufs_test_slots (1);
  assert (ufs_test_slot_take () == 0);
  gHostPanic = true;
  assert (hostRead4k (0, 1, 1, out.data ()) == kIOReturnNotReady && !m.doorbells && !gHost.poisoned);
  // Tracked Data buffers: the actual transport distinguishes a live caller PRDT
  // from a completed error, a refusal before ringing and a timeout in the bounce area.
  uint8_t *stage = memory + ufsSlotDataOffset (2);
  for (Fault f : { Fault::Timeout, Fault::Fatal, Fault::Residual, Fault::Busy }) {
    for (bool direct : { false, true }) {
      for (bool write : { false, true }) {
        reset (f);
        if (direct) gTestDmaStage = stage;
        if (f == Fault::Busy) m.busyLeft = 1000;
        assert (hostStoreOpen (100, 64));
        bool live = true;
        const auto result = write ? hostWrite4k (0, 100, 1, stage, true, &live) : hostRead4k (0, 100, 1, stage, &live);
        assert (result != kIOReturnSuccess && live == (direct && (f == Fault::Timeout || f == Fault::Fatal)));
        if (write) assert (m.device[ufsSlotUcdOffset (0) + 17] == 0x08);  // Data and bitmap writes both use FUA.
        assert (m.doorbells == (f == Fault::Busy ? kBusyRetries + 1 : 1));
      }
    }
  }
  reset (); assert (hostStoreOpen (100, 64));
  gTestDmaStage = stage;
  bool live = true;
  assert (hostWrite4k (0, 99, 1, stage, true, &live) == kIOReturnBadArgument && !live && !m.doorbells);
  assert (hostWrite4k (0, 100, 1, stage, false, &live) == kIOReturnSuccess && !live);
  assert (m.device[ufsSlotUcdOffset (0) + 16] == 0x2a && m.device[ufsSlotUcdOffset (0) + 17] == 0);
  assert (hostSyncCache () == kIOReturnSuccess && m.syncs == 1);
  assert (m.device[ufsSlotUcdOffset (0) + 16] == 0x35 && m.device[ufsSlotUcdOffset (0) + 17] == 0);
  // A caller that cannot quarantine its buffer must use the controller-owned staging area.
  for (bool write : {false, true}) {
    reset ();
    assert (hostStoreOpen (100, 64));
    gTestDmaStage = stage;
    const auto result = write ? hostWrite4k (0, 100, 1, stage) : hostRead4k (0, 100, 1, stage);
    assert (result == kIOReturnSuccess);
    const auto *entry = m.device.data () + ufsSlotUcdOffset (0) + kPrdtOffset;
    uint32_t low, high;
    memcpy (&low, entry, sizeof (low));
    memcpy (&high, entry + 4, sizeof (high));
    assert ((uint64_t (high) << 32 | low) == gHost.phys + ufsSlotDataOffset (0));
  }
  for (bool direct : {false, true})
    for (bool fua : {false, true})
      for (Fault fault : {Fault::None, Fault::Busy, Fault::TaskSetFull, Fault::Ocs, Fault::CheckCondition,
                          Fault::Residual, Fault::Underflow, Fault::Timeout, Fault::Fatal, Fault::StuckWithReply})
        checkWriteCacheMaintenance (direct, fua, fault);
  for (bool direct : {false, true})
    for (Fault fault : {Fault::None, Fault::Busy, Fault::TaskSetFull, Fault::Ocs, Fault::CheckCondition, Fault::Empty,
                        Fault::Tag, Fault::Residual, Fault::Underflow, Fault::Timeout, Fault::Fatal, Fault::StuckWithReply})
      checkReadCacheMaintenance (direct, fault);
  puts ("PASS: cache maintenance, 40 WRITE and 24 READ cases across bounce, direct, retry and faults");
  // native-ufs-suspend=0 and native-ufs-ahit absent (today's): nothing here ever held the queue, entered Hibern8 or set AHIT.
  assert (!gHostHeld && gHoldWaits == 0 && m.enterCommands == 0 && reg (0x18) == 0 && gPower.suspends == 0);
  puts ("PASS: command slots: per-slot entry, descriptor, tag and data; pool; busy and task-set-full retries; panic slot; one-slot fallback");
  // combined13: the inherited command lists are logged once per bring-up from registers only (no write, no descriptor read)
  reset (); reg (0x00) = 0x0007001f | 0x40000000; reg (0x300) = 2; reg (0x50) = 0x89a01000; reg (0x54) = 0x2; reg (0x70) = 0x89a05000; reg (0x74) = 0x2; reg (0x60) = 1; reg (0x80) = 1;
  hostLogInheritedLists (false);
  assert (gPowerLines.size () == 1 && m.writes == 0);
  assert (gPowerLines[0] == "EFI_MAP_DMA sid=0x60 phase=before-takeover mcq=0 transfer_iova=0x289a01000 transfer_slots=32 transfer_run=0x1 transfer_doorbell=0x0 "
                            "task_iova=0x289a05000 task_slots=8 task_run=0x1 task_doorbell=0x0");
  gPowerLines.clear ();
  reset (); reg (0x00) = 0x40000000; reg (0x300) = 1; reg (0x50) = 0x1000;
  hostLogInheritedLists (false);
  assert (gPowerLines.size () == 1 && gPowerLines[0].find ("mcq=1 transfer_iova=0x1000 ") != std::string::npos);
  gPowerLines.clear ();
  reset (); reg (0x60) = 0; reg (0x80) = 0;
  hostLogInheritedLists (true);
  assert (gPowerLines.size () == 1 && gPowerLines[0] == "EFI_MAP_DMA sid=0x60 phase=legacy-transfer-list-stopped transfer_run=0x0 task_run=0x0" && m.writes == 0);
  gPowerLines.clear ();
  puts ("PASS: combined13 inherited UFS command lists logged from registers only (before takeover, MCQ flag, after the stop)");
  puts ("PASS: command/queue path; malformed responses, bounds, short reads, sense, quarantine, queue refusal, MCQ guard, the SM8750 "
        "link (auto-hibernate off, Hibern8 exit and its faults, aggregation off): unchanged with the hold and Hibern8 enter compiled in");
}
