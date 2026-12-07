// SPDX-License-Identifier: BSD-2-Clause-Patent
// Compile the SAME command, queue and power code as the kernel (RootCommands.h, RootQueue.h, RootPower.h). Test-only callbacks
// replace physical I/O, the clock and synchronization, not descriptor, response, link or power logic.
// From ShengUfs b11de87 tests/RootCommandsBridge.cpp and UniXNU-Odin3 6d58c09 tests/RootCommandsBridge.cpp (BSD-2-Clause-Patent,
// blu-sharky; ../UPSTREAM); UniXNU-piano: the slot pool's sleep hook, the hold, RootPower.h's port (IOSleep, hostPowerLog,
// hostPowerPanic), a clock that advances on every read (hostWaitRegister polls without IODelay on SM8750).
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cassert>
#include <string>
#include <vector>
// UniXNU-piano 2026-11-29 (ufs-ahit): RootRecover.h's link recovery compiled in, as in the kernel (it is armed only by a test).
#define NATIVE_UFS_RECOVER 1
#include "../RootDiagnostics.h"
#include "../TransferPoll.h"
using IOReturn = uint32_t;
constexpr IOReturn kIOReturnSuccess = 0, kIOReturnError = 0xe00002bc, kIOReturnBadArgument = 0xe00002c2, kIOReturnIOError = 0xe00002ca,
                   kIOReturnBusy = 0xe00002d5, kIOReturnTimeout = 0xe00002d6, kIOReturnNotReady = 0xe00002d8;
#include "../RootTransportLayout.h"
constexpr unsigned kMicrosecondScale = 1;
constexpr unsigned kMillisecondScale = 1000;
static UfsRootDiagnostics gRootDiagnostic;
struct Host { uint8_t *virt; uint64_t phys; UfsAtomicField<bool, true> ready, poisoned; uintptr_t hc; void *lock; };
static Host gHost;
alignas(16384) static uint8_t memory[kDmaBytes];
using Callback = uint64_t (*) (unsigned operation, uint64_t address, uint64_t value, void *bytes);
static Callback callback;
// 0: MMIO read; 1: ordered MMIO write; 2: release DMA; 3: acquire DMA; 4: monotonic microseconds (advances on every read);
// 5: delay microseconds; 6: a thread would sleep on `address` (the hold, or the slot pool). Callbacks must not throw.
static uint32_t read32 (uintptr_t, unsigned offset) { return uint32_t (callback (0, offset, 0, nullptr)); }
static void hostWrite (unsigned offset, uint32_t value) { callback (1, offset, value, nullptr); }
static void cacheCivac (const void *start, size_t length)
{
  callback (2, gHost.phys + uint64_t (static_cast<const uint8_t *> (start) - memory), length, const_cast<void *> (start));
}
static void cacheInvalidate (const void *start, size_t length)
{
  callback (3, gHost.phys + uint64_t (static_cast<const uint8_t *> (start) - memory), length, const_cast<void *> (start));
}
static uint64_t mach_absolute_time () { return callback (4, 0, 0, nullptr); }
static void clock_interval_to_deadline (uint32_t interval, unsigned scale, uint64_t *deadline)
{
  *deadline = mach_absolute_time () + uint64_t (interval) * scale;
}
[[maybe_unused]] static void IODelay (uint32_t us) { callback (5, 0, us, nullptr); }
static void IOSleep (uint32_t ms) { callback (5, 0, uint64_t (ms) * 1000, nullptr); }
struct IOLock;
static void IOLockLock (void *) {}
static void IOLockUnlock (void *) {}
static bool IOLockTryLock (void *) { return true; }
constexpr int THREAD_UNINT = 0;
// Single-threaded: a sleeping taker hands control to the model (op 6), which plays the other thread (e.g. the wake that releases the
// hold) and returns; the caller's loop then checks its condition again.
static int IOLockSleep (void *, void *event, int) { callback (6, uint64_t (reinterpret_cast<uintptr_t> (event)), 0, nullptr); return 0; }
static void IOLockWakeup (void *, void *, bool) {}
static IOReturn recordTransport (IOReturn result, uint32_t ocs)
{
  gRootDiagnostic.result = result;
  gRootDiagnostic.ocs = ocs;
  return result;
}
#ifdef UFS_TEST_IRQ_PORT
// tests/CompletionIrq.cpp: the port of native-ufs-irq=1 (CompletionIrq.h), defined by the test after RootCommands.h.
static uint32_t hostCompletionCount (unsigned slot);
static bool hostInterruptMode ();
static bool hostIrqIssue (uint32_t bit);
static void hostIrqQuiesce (bool quiesce);
static void hostWaitCompletion (unsigned slot, uint32_t seen, uint64_t started, uint32_t bytes, uint64_t *slept);
// k11-ufs-irq: the UIC command's completion wait (RootQueue.h's hostLinkCommand), the test's port of hostWaitUic.
static uint32_t hostUicSeen (void);
static bool hostWaitUic (uint32_t seen, unsigned timeoutMs);
#else
// Polling port: no completion interrupt.
static uint32_t hostCompletionCount (unsigned) { return 0; }
static bool hostInterruptMode () { return false; }
static bool hostIrqIssue (uint32_t) { return false; }
static void hostIrqQuiesce (bool) {}
static void hostWaitCompletion (unsigned, uint32_t, uint64_t, uint32_t, uint64_t *) { IODelay (2); }
// The UCCS wait as the poll of before (the model's clock advances on every read): nothing is announced, the register's
// bit decides, to the same bounded deadline as hostWaitRegister.
static uint32_t hostUicSeen (void) { return 0; }
static bool hostWaitUic (uint32_t, unsigned timeoutMs)
{
  uint64_t deadline;
  clock_interval_to_deadline (timeoutMs, kMillisecondScale, &deadline);
  do {
    if (read32 (gHost.hc, 0x20) & (1U << 10)) return true;
  } while (mach_absolute_time () < deadline);
  return false;
}
#endif
#ifdef UFS_TEST_WAIT_PORT
// a test of the wait hooks defines them (ufs-qos: CpuQos.h, ufsIrqObserve)
static void hostWaitBegin ();
static void hostWaitEnd (uint32_t bytes, uint64_t waited, uint64_t slept);
#else
static void hostWaitBegin () {}
static void hostWaitEnd (uint32_t, uint64_t, uint64_t) {}
#endif
// Map a test stage when requested. The default tests still use the slot bounce area.
static const void *gTestDmaStage;
static uint64_t (*gTestDmaMap) (const uint8_t *);
static uint64_t hostDmaAddress (const void *p)
{
  if (gTestDmaMap) return gTestDmaMap (static_cast<const uint8_t *> (p));
  return p == gTestDmaStage ? gHost.phys + (static_cast<const uint8_t *> (p) - memory) : 0;
}
// native-ufs-perf's accounting off (the kext's default): the command path's spans and depth hooks do nothing.
static uint64_t hostPerfNow () { return 0; }
static void hostPerfSpan (unsigned, uint64_t, uint64_t) {}
static void hostPerfDepth (int) {}
#include "../RootQueue.h"
#include "../RootCommands.h"
// RootPower.h's port.
static std::vector<std::string> gPowerLines;
static std::string gPanicText;
static unsigned gPanics;
static uint64_t hostPowerMicros (uint64_t ticks) { return ticks; }
static void hostPowerLog (const char *format, ...) __attribute__ ((format (printf, 1, 2)));
static void hostPowerLog (const char *format, ...)
{
  char line[512];
  va_list ap;
  va_start (ap, format);
  vsnprintf (line, sizeof (line), format, ap);
  va_end (ap);
  gPowerLines.push_back (line);
  if (getenv ("UFS_TEST_VERBOSE")) printf ("  NativeUfs: %s\n", line);
}
static void hostPowerPanic (const char *text)
{
  ++gPanics;
  gPanicText = text;
  if (getenv ("UFS_TEST_VERBOSE")) printf ("  panic: NativeUfs: %s\n", text);
}
// RootQueue.h's aggregation notices (ufs-iacr), as the kernel's hostPowerLog lines.
static void hostIacrNotice (const char *detail)
{
  hostPowerLog ("interrupt aggregation: %s", detail);
}
#include "../RootPower.h"
// RootRecover.h's port: one thread (the recovery's own commands are this thread's), no interrupt, the hold's linger noted.
static IOLock *gRecoverLock = nullptr;
static uint64_t gTestAhitIdleUs = 0;
static unsigned gTestIrqRestores = 0;
static uintptr_t hostRecoverSelf () { return 1; }
static bool hostRecoverCanBlock () { return true; }
static void hostRecoverIrq (bool restore) { if (restore) ++gTestIrqRestores; }
static void hostRecoverAhitChanged (uint64_t idleUs) { gTestAhitIdleUs = idleUs; }
#include "../RootRecover.h"
static unsigned haltSyncIssued, haltSyncDone;
#include "../../include/PianoHaltTrace.h"
extern "C" void piano_halt_stage(unsigned event) {
  if (event == PH_UFS_ISSUED) ++haltSyncIssued;
  if (event == PH_UFS_DONE) ++haltSyncDone;
}
#include "../RootShutdown.h"

static bool linesContain (const char *needle)
{
  for (const std::string &line : gPowerLines)
    if (line.find (needle) != std::string::npos) return true;
  return false;
}

static void ufs_test_reset (Callback cb, uint64_t physical)
{
  callback = cb;
  gShutdownStarted = gShutdownFinished = gSleepChanging = false;
  memset (memory, 0, sizeof (memory));
  gHost = { memory, physical, true, false, 0x1000, nullptr };
  gRootDiagnostic = UfsRootDiagnostics {};
  gStoreOpen = gLogOpen = gSharedOpen = false;
  gStoreFirst = gStoreBlocks = gLogFirst = gLogBlocks = 0;
  hostSlotGeometryRegionA (kRegionSlots);
  hostSlotsInit (kRegionSlots, nullptr);
  gHostPanic = false;
  gPanicSlotBusy = gPanicSingleReserved = false;
  gOutstanding = 0;
  gTestDmaStage = nullptr;
  gTestDmaMap = nullptr;
  gZeroCopy = true;
  gSlotWaitHead = gSlotWaitTail = nullptr;
  gSlotsBusy = 0;
  gHostHeld = false;
  gHoldWaits = 0;
  gPower = UfsPowerStatus {};
  gRecover = UfsRecoverState {};
  gRecover.mode = kRecoverOff;     // as without auto-hibernate: a test arms it
  gSnap = UfsLinkSnapshot {};
  gAh8Clk = 0;
  for (unsigned i = 0; i < kSlots; ++i) { gSlotEpoch[i] = 0; gSlotTimeoutUs[i] = 0; }
  gSlotCold = 0;
  gLunsAnswered = 0;
  gUfsIacr = gUfsIacrActive = false;
  gTestAhitIdleUs = 0;
  gTestIrqRestores = 0;
  gPowerVeto = nullptr;
  gPowerLines.clear ();
  gPanicText.clear ();
  gPanics = 0;
}
static void ufs_test_slots (unsigned count) { hostSlotGeometryRegionA (count); hostSlotsInit (count, nullptr); }
static int ufs_test_slot_take () { bool pooled; UfsSlot slot = hostSlotTake (&pooled); return pooled ? int (slot.index) : -1 - int (slot.index); }
static void ufs_test_slot_give (unsigned index) { hostSlotGive (ufsSlot (index), true); }
static uint32_t ufs_test_scsi_slot (unsigned slot, uint8_t lun, const uint8_t *cdb, unsigned length, uint32_t bytes, uint32_t *scsi)
{
  return hostScsiDir (ufsSlot (slot), lun, cdb, length, bytes ? 2U : 0U, bytes, 200000, scsi);
}
static bool ufs_test_stop_queue () { const char *why = nullptr; return hostStopQueue (&why); }
static bool ufs_test_start_queue () { const char *why = nullptr; return hostStartQueue (&why); }
static uint32_t ufs_test_scsi (uint8_t lun, const uint8_t *cdb, unsigned length, bool read, uint32_t bytes, uint32_t *scsi)
{
  return hostScsi (lun, cdb, length, read, bytes, 200000, scsi);
}
