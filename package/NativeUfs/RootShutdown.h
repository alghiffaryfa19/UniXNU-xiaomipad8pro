// SPDX-License-Identifier: BSD-2-Clause-Patent
// Terminal fence for the PM halt worker. A timed-out descriptor stays owned by
// the controller until reset. Never clear its doorbell, retry or reopen admission.
#include "../include/PianoHaltTrace.h"

static bool gShutdownFinished, gSleepChanging;

static IOReturn hostShutdownCommands (const char **step)
{
  uint64_t deadline;
  clock_interval_to_deadline (750, kMillisecondScale, &deadline);
  for (;;) {
    if (gHostPanic || !gHost.ready || gHost.poisoned) return kIOReturnNotReady;
    if (IOLockTryLock (gSlotLock)) {
      // A taker queued before closure has no slot yet. Reject it and release
      // sleepers on the reversible suspend hold without releasing that hold.
      while (auto *waiter = gSlotWaitHead) {
        gSlotWaitHead = waiter->next;
        waiter->slot = -2;
        IOLockWakeup (gSlotLock, waiter, true);
      }
      gSlotWaitTail = nullptr;
      gSlotPreferred = 0;
      if (gHostHeld) IOLockWakeup (gSlotLock, &gHostHeld, false);
      const bool idle = !gSlotTaken && !__atomic_load_n (&gOutstanding, __ATOMIC_ACQUIRE) &&
          !__atomic_load_n (&gSleepChanging, __ATOMIC_SEQ_CST) && !hostRecoverBusy ();
      const bool held = gHostHeld;
      IOLockUnlock (gSlotLock);
      // Serialize with a recovery/sysctl that checked admission just before closure.
      bool recoveryIdle = !gRecoverLock;
      if (idle && gRecoverLock && IOLockTryLock (gRecoverLock)) {
        recoveryIdle = !hostRecoverBusy ();
        IOLockUnlock (gRecoverLock);
      }
      if (idle && recoveryIdle) {
        if (held || read32 (gHost.hc, 0x58) || read32 (gHost.hc, 0x78) ||
            (read32 (gHost.hc, 0x20) & kUfsFatalStatus)) return kIOReturnNotReady;
        break;
      }
    }
    if (mach_absolute_time () >= deadline) return kIOReturnTimeout;
    IOSleep (1);
  }

  const UfsSlot slot = ufsSlot (0);
  *step = "cache sync";
  hostPowerLog ("shutdown: cache sync issued (LU 0)");
  const uint64_t start = mach_absolute_time ();
  const uint8_t sync[10] = { 0x35 }; // whole-LU SYNCHRONIZE CACHE(10)
  uint32_t scsi;
  IOReturn rc = hostScsiIssue (slot, 0, sync, sizeof (sync), 0, 0, 1000000, &deadline, &scsi);
  if (rc != kIOReturnSuccess) return rc;
  piano_halt_stage (PH_UFS_ISSUED); // doorbell has been rung
  rc = hostScsiAwait (slot, 0, 0, 0, deadline, &scsi);
  if (rc != kIOReturnSuccess) return rc;
  piano_halt_stage (PH_UFS_DONE);
  hostPowerLog ("shutdown: cache sync completed in %llu ms",
                (unsigned long long) (hostPowerMicros (mach_absolute_time () - start) / 1000));

  *step = "power-down";
  if (gHostPanic) return kIOReturnNotReady;
  const uint8_t stop[6] = { 0x1b, 0, 0, 0, 0x30, 0 };
  rc = hostScsiDir (slot, 0xd0, stop, sizeof (stop), 0, 0, 500000, &scsi);
  if (rc != kIOReturnSuccess) return rc;
  hostPowerLog ("shutdown: power-down completed (device W-LU)");

  // Firmware owns the HBA and clocks. Leave the powered-down device in
  // Hibern8 until PSCI. AHIT may already have put the link there.
  *step = "Hibern8";
  if (gHostPanic || !IOLockTryLock (gHost.lock)) return kIOReturnNotReady;
  const char *why = nullptr;
  uint32_t tx = 0;
  bool ok = true;
  if (read32 (gHost.hc, 0x18)) {
    hostWrite (0x18, 0);
    ok = !read32 (gHost.hc, 0x18) && hostTxState (&tx, &why);
  }
  if (ok && tx != kTxHibern8) ok = hostLinkCommand (0x17, 0, &why);
  IOLockUnlock (gHost.lock);
  if (!ok && why) *step = why;
  return ok ? kIOReturnSuccess : kIOReturnIOError;
}

static void hostShutdown (bool safeContext)
{
  if (!safeContext || gHostPanic) return;
  if (__atomic_exchange_n (&gShutdownStarted, true, __ATOMIC_SEQ_CST)) {
    uint64_t deadline;
    clock_interval_to_deadline (3200, kMillisecondScale, &deadline);
    while (!__atomic_load_n (&gShutdownFinished, __ATOMIC_ACQUIRE) && mach_absolute_time () < deadline)
      IOSleep (1);
    return;
  }
  const char *step = "drain";
  const IOReturn rc = hostShutdownCommands (&step);
  if (rc != kIOReturnSuccess)
    hostPowerLog ("shutdown: %s %s (%#x), proceeding to reset/power-off", step,
                  rc == kIOReturnTimeout ? "timed out" : "failed", rc);
  __atomic_store_n (&gShutdownFinished, true, __ATOMIC_RELEASE);
}
