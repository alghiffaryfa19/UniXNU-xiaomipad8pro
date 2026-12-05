// SPDX-License-Identifier: BSD-2-Clause-Patent
// RootRecover.h: run-time auto-hibernate with error detection and link recovery (UniXNU-piano 2026-11-29, ufs-ahit). Written for
// UniXNU-piano. UFSHCI (JEDEC JESD223) and Linux ufshcd.c / ufs-qcom.c were read as the specification of the hardware's behaviour only
// (the auto-hibernate error rule, the UIC error classes, the error handler's order: hold, clear, host reset, link start-up, power mode,
// device init, requeue; ufs-qcom's hooks around HCE and the link start-up); nothing is taken from their code. Included after
// RootPower.h; shared with the host harness (tests/RootRecover.cpp), whose port supplies the MMIO, the clock, the locks and:
//   uintptr_t hostRecoverSelf ()            the calling thread (one recovery runs at a time, its own commands pass the gate)
//   bool hostRecoverCanBlock ()             the caller may sleep (a recovery sleeps; a caller that cannot fails as before)
//   void hostRecoverIrq (bool restore)      the completion interrupt masked for a recovery, back after it (a fatal state forgiven)
//   void hostRecoverAhitChanged (uint64_t)  the auto-hibernate idle time in us, 0 off (the CPU latency hold's linger follows it)
//   IOLock *gRecoverLock                    the recovery's lock (its waiters sleep on it)
//
// What it does (docs/drivers/ufs.md §12.10):
//   * Detection, at every poll of a command while armed: IS.UHES / UHXS (the controller's own Hibern8 enter / exit) are counted and
//     cleared; with HCS.UPMCRS not PWR_LOCAL they are an auto-hibernate error (Linux: link broken). IS.UE: the five UIC error code
//     registers are read (they clear on read); a PA_INIT data link error or a network, transport or DME error breaks the link (Linux
//     resets for them), PHY adapter and other data link errors are counted only (the link layer retried them). A broken link, a fatal
//     IS bit or a command timeout ends the wait and enters the recovery.
//   * Recovery (one at a time; every other waiter sleeps until it ends): the doorbell gate is closed (no new doorbell, the rings in
//     progress finish), the evidence logged. A suspect auto-hibernate event with the link up and no fatal status first gets 50 ms for
//     the commands in flight to finish by themselves (then nothing is touched: they are polled again). Otherwise every command in flight
//     loses its doorbell (a new epoch) and:
//       tier 1 (link, mode >= 1): only when the commands cannot have reached the device (TX lane 0 in HIBERN8, or the Hibern8 exit
//              failed) and no fatal bit: AHIT 0, the doorbells cleared (UTRLCLR), the link out of Hibern8 (three tries), a NOP OUT;
//       tier 2 (host reset, mode >= 2): HCE 0 -> 1, the vendor registers and UniPro attributes the boot firmware set restored from
//              the snapshot taken when auto-hibernate first went on, DME_LINKSTARTUP (three tries), the power mode back to the
//              snapshot's gear/lanes/series (HS-G5 x2 rate B here), the request list again, NOP OUT, fDeviceInit, the power mode of
//              the device, TEST UNIT READY to every logical unit that ever answered (their unit attention), the WriteBooster flags;
//              tried twice.
//     Then AHIT as it was, the interrupt back, the gate open: each command in flight is rung again (its waiter's requeue, up to
//     kUfsRequeueMax times) and runs as if nothing happened. Unrecovered: the transport is quarantined exactly as before (no hang:
//     every step is bounded).
//   * Stop rule: kAutoOffRecoveries recoveries within kAutoOffWindowS with auto-hibernate on turn auto-hibernate off (logged once;
//     the sysctl turns it on again).
// Durability: a requeued write is the same WRITE(10) of the same data to the same blocks (idempotent; nothing that depends on it was
// acknowledged); FUA writes (the Data store) are on the medium when acknowledged. A tier 2 re-initialises the device: a non-FUA write
// acknowledged before it and not yet covered by a SYNCHRONIZE CACHE may be lost if the device dropped its cache; the line says how many.
#pragma once

static constexpr uint32_t kIsUe = 1U << 2, kIsUpms = 1U << 4, kIsUhxs = 1U << 5, kIsUhes = 1U << 6, kIsUlss = 1U << 8,
                          kIsUccs = 1U << 10;
static constexpr uint32_t kUfsLinkEventBits = kIsUe | kIsUhxs | kIsUhes;
enum : uint32_t { kRecoverOff = 0, kRecoverLink = 1, kRecoverReset = 2, kRecoverAlways = 3 };
enum : uint32_t { kBreakNone = 0, kBreakExit = 1, kBreakEnter = 2, kBreakUic = 3 };
static constexpr uint8_t kRecoverWbFlags[3] = { 0x0e, 0x10, 0x0f };   // RootDevice.h's order: enable, flush in Hibern8, flush
static constexpr unsigned kAutoOffRecoveries = 3;
static constexpr uint32_t kAutoOffWindowS = 600;
static constexpr uint32_t kHealMs = 50;
// This many suspect auto-hibernate events in a row that healed by themselves (no command failed): the error rule misreads this
// controller's UPMCRS after its own transitions; from then on such events are counted only (timeouts and fatal bits still recover).
static constexpr uint32_t kHealLimit = 8;

// What the boot firmware set that a host reset clears (taken once, link active, before auto-hibernate first goes on).
// Vendor registers (ufs-qcom: SYS1CLK_1US, TX_SYMBOL_CLK_NS_US, PARAM0, CFG0, CFG1, CFG2, UNIPRO_CFG, AH8_CFG).
static constexpr uint16_t kSnapVendor[] = { 0xc0, 0xc4, 0xd0, 0xd8, 0xdc, 0xe0, 0xf8, 0xfc };
static constexpr unsigned kSnapVendors = sizeof (kSnapVendor) / sizeof (kSnapVendor[0]);
// Local UniPro attributes: before the link start-up (the core clock, LCC off, the clock gating attributes), the tuning, and the power
// mode change (gears, lanes, terminations, series, the power mode user data and timeouts, the adapt type, PA_PWRMODE last).
struct UfsSnapAttr { uint16_t id; uint8_t phase; };   // phase 0 before the link start-up, 1 after it, 2 the power mode change
static constexpr UfsSnapAttr kSnapLocal[] = {
  { 0xd002, 0 }, { 0x9007, 0 }, { 0x155e, 0 }, { 0xa00b, 0 }, { 0x9004, 0 },
  { 0x15a8, 1 }, { 0x15a7, 1 },
  { 0x1568, 2 }, { 0x1583, 2 }, { 0x1560, 2 }, { 0x1580, 2 }, { 0x1569, 2 }, { 0x1584, 2 }, { 0x156a, 2 },
  { 0x15b0, 2 }, { 0x15b1, 2 }, { 0x15b2, 2 }, { 0x15b3, 2 }, { 0x15b4, 2 }, { 0x15b5, 2 },
  { 0xd041, 2 }, { 0xd042, 2 }, { 0xd043, 2 }, { 0x15d4, 2 }, { 0x1571, 2 } };
static constexpr unsigned kSnapLocals = sizeof (kSnapLocal) / sizeof (kSnapLocal[0]);
static constexpr uint16_t kSnapPeer[] = { 0x15a8, 0x15a7 };   // PA_TACTIVATE, PA_HIBERN8TIME of the device
static constexpr unsigned kSnapPeers = sizeof (kSnapPeer) / sizeof (kSnapPeer[0]);
static constexpr uint16_t kAttrTxGear = 0x1568, kAttrRxGear = 0x1583, kAttrAdapt = 0x15d4, kAttrPwrMode = 0x1571;
struct UfsLinkSnapshot {
  bool taken = false;
  uint32_t vendor[kSnapVendors] = {};
  uint32_t local[kSnapLocals] = {}, localOk = 0;
  uint32_t peer[kSnapPeers] = {}, peerOk = 0;
};
static UfsLinkSnapshot gSnap;
static uint32_t gAh8Clk = 1;          // machdep.native_ufs_ah8_clk (hostAh8ClockSet)

struct UfsRecoverState {
  uint32_t mode = kRecoverReset;      // machdep.native_ufs_recover / native-ufs-recover=N
  bool everAhit = false;              // auto-hibernate went on since the boot: modes 1-2 are armed from then on
  // the doorbell gate
  uint32_t issuing = 0;
  bool closed = false;
  uint32_t epoch = 0;
  // one recovery (or a gated AHIT change) at a time
  bool running = false;
  uintptr_t owner = 0;
  uint32_t seq = 0;
  bool scanning = false;
  // auto-hibernate's idle rule (ticks; 0 off)
  uint64_t idleTicks = 0, idleSince = 0;
  bool autoOffDone = false;
  uint64_t windowStart = 0;
  uint32_t windowCount = 0;
  uint32_t wbFlags = 0;               // bit k: kWbFlags[k] read 1 after the bring-up (set again after a host reset)
  // counters (relaxed)
  uint64_t h8Enter = 0, h8Exit = 0, ah8Errors = 0, uicErrors = 0, uicBroken = 0;
  // the controller's own auto Hibern8, inferred from the cold commands (this controller never latches IS.UHES/UHXS on the auto
  // path, AHIT-H8.md §3): one exit per cold command, the entry that preceded it counted with it.
  uint64_t ah8EntersInferred = 0, ah8ExitsInferred = 0;
  uint64_t recoveries = 0, healed = 0, linkOk = 0, resetOk = 0, failed = 0, requeued = 0, repolled = 0, autoOff = 0, tests = 0;
  uint64_t cold = 0, coldTicks = 0, coldMaxTicks = 0, warm = 0, warmTicks = 0;
  uint64_t unsyncedWrites = 0;
  uint64_t lastUs = 0;
  uint32_t lastIs = 0, lastHcs = 0, lastDb = 0, lastTx = 0xffffffff, lastUec[5] = {}, lastAbandoned = 0;
  uint32_t breakKind = 0;             // what the scan last found broken (kBreak*), taken by the recovery
  bool ah8CountOnly = false;          // kHealLimit heals in a row: auto-hibernate events no longer break the link
  uint32_t healRun = 0;
  const char *lastWhy = "", *lastTier = "none";
};
static UfsRecoverState gRecover;

static uint64_t recoverTicks (uint64_t us)
{
  uint64_t deadline = 0;
  const uint64_t now = mach_absolute_time ();
  clock_interval_to_deadline (static_cast<uint32_t> (us), kMicrosecondScale, &deadline);
  return deadline > now ? deadline - now : 1;
}
static void recoverBump (uint64_t &counter, uint64_t by = 1) { __atomic_fetch_add (&counter, by, __ATOMIC_RELAXED); }
static uint64_t recoverRead (const uint64_t &counter) { return __atomic_load_n (&counter, __ATOMIC_RELAXED); }

static bool hostRecoverArmed (void)
{
  const uint32_t mode = __atomic_load_n (&gRecover.mode, __ATOMIC_RELAXED);
  return !hostShuttingDown () && (mode == kRecoverAlways || (mode != kRecoverOff && __atomic_load_n (&gRecover.everAhit, __ATOMIC_RELAXED)));
}
static bool hostRecoverOwn (void)
{
  return __atomic_load_n (&gRecover.running, __ATOMIC_ACQUIRE) && __atomic_load_n (&gRecover.owner, __ATOMIC_ACQUIRE) == hostRecoverSelf ();
}
static bool hostRecoverBusy (void) { return __atomic_load_n (&gRecover.running, __ATOMIC_ACQUIRE); }

// ---- The doorbell gate ---------------------------------------------------------------------------------------------------
static uint32_t hostRecoverGateEnter (const UfsSlot &)
{
  if (hostRecoverOwn ()) return __atomic_load_n (&gRecover.epoch, __ATOMIC_SEQ_CST);
  for (;;) {
    __atomic_add_fetch (&gRecover.issuing, 1U, __ATOMIC_SEQ_CST);
    if (!__atomic_load_n (&gRecover.closed, __ATOMIC_SEQ_CST)) return __atomic_load_n (&gRecover.epoch, __ATOMIC_SEQ_CST);
    __atomic_sub_fetch (&gRecover.issuing, 1U, __ATOMIC_SEQ_CST);
    IOLockLock (gRecoverLock);
    while (__atomic_load_n (&gRecover.closed, __ATOMIC_SEQ_CST)) IOLockSleep (gRecoverLock, &gRecover.closed, THREAD_UNINT);
    IOLockUnlock (gRecoverLock);
  }
}
static void hostRecoverGateLeave (void)
{
  if (!hostRecoverOwn ()) __atomic_sub_fetch (&gRecover.issuing, 1U, __ATOMIC_SEQ_CST);
}
// Closed: no doorbell from now on but the recovery's own, and the rings in progress have finished (nobody sleeps inside the gate:
// a ring is microseconds; bounded at 100 ms all the same).
static void hostGateClose (void)
{
  IOLockLock (gRecoverLock);
  __atomic_store_n (&gRecover.closed, true, __ATOMIC_SEQ_CST);
  IOLockUnlock (gRecoverLock);
  for (unsigned us = 0; __atomic_load_n (&gRecover.issuing, __ATOMIC_SEQ_CST) && us < 100000; ++us) IODelay (1);
}
static void hostGateOpen (void)
{
  IOLockLock (gRecoverLock);
  __atomic_store_n (&gRecover.closed, false, __ATOMIC_SEQ_CST);
  IOLockWakeup (gRecoverLock, &gRecover.closed, false);
  IOLockUnlock (gRecoverLock);
}

// ---- Detection ---------------------------------------------------------------------------------------------------------
// The UIC error code registers (read clears them) into gRecover.lastUec; true when one of them breaks the link (Linux resets for a
// data link PA_INIT error and for network, transport and DME errors; PHY adapter and other data link errors were retried by the link).
static bool hostUicErrorsRead (void)
{
  uint32_t uec[5];
  for (unsigned i = 0; i < 5; ++i) uec[i] = read32 (gHost.hc, 0x38 + 4 * i);
  bool any = false;
  for (unsigned i = 0; i < 5; ++i) if (uec[i] & 0x80000000U) { any = true; gRecover.lastUec[i] = uec[i]; }
  if (!any) return false;
  return ((uec[1] & 0x80000000U) && (uec[1] & 0x2000U)) || ((uec[2] & 0x80000000U) && (uec[2] & 7)) ||
         ((uec[3] & 0x80000000U) && (uec[3] & 0x7f)) || ((uec[4] & 0x80000000U) && (uec[4] & 1));
}

// One thread at a time scans and clears the link event bits; the others' polls go on (they see the requeue when it comes). Never while
// the gate is closed: a recovery's or an AHIT change's own UIC command waits for UHXS / UHES itself.
static uint32_t hostLinkEventScan (void)
{
  if (__atomic_load_n (&gRecover.closed, __ATOMIC_ACQUIRE) || __atomic_exchange_n (&gRecover.scanning, true, __ATOMIC_ACQUIRE)) return 0;
  const uint32_t is = read32 (gHost.hc, 0x20) & kUfsLinkEventBits;
  bool broken = false;
  if (is) {
    const uint32_t upmcrs = (read32 (gHost.hc, 0x30) >> 8) & 7;
    hostWrite (0x20, is);
    if (is & kIsUhes) recoverBump (gRecover.h8Enter);
    if (is & kIsUhxs) recoverBump (gRecover.h8Exit);
    if ((is & (kIsUhes | kIsUhxs)) && upmcrs != 1 && __atomic_load_n (&gRecover.ah8CountOnly, __ATOMIC_RELAXED)) {
      recoverBump (gRecover.ah8Errors);
    } else if ((is & (kIsUhes | kIsUhxs)) && upmcrs != 1) {
      recoverBump (gRecover.ah8Errors);
      __atomic_store_n (&gRecover.breakKind, (is & kIsUhxs) ? uint32_t (kBreakExit) : uint32_t (kBreakEnter), __ATOMIC_RELAXED);
      gRecover.lastIs = is;
      gRecover.lastHcs = read32 (gHost.hc, 0x30);
      broken = true;
    }
    if (is & kIsUe) {
      recoverBump (gRecover.uicErrors);
      if (hostUicErrorsRead ()) {
        recoverBump (gRecover.uicBroken);
        // (an exit error found by this scan keeps its name: the UIC error is usually that exit's own)
        if (!broken) __atomic_store_n (&gRecover.breakKind, uint32_t (kBreakUic), __ATOMIC_RELAXED);
        broken = true;
      }
    }
  }
  __atomic_store_n (&gRecover.scanning, false, __ATOMIC_RELEASE);
  return broken ? kUfsSyntheticBroken : 0;
}

static uint32_t hostLinkEvents (const UfsSlot &slot, uint32_t is)
{
  if (hostRecoverOwn ()) return 0;
  uint32_t synthetic = (is & kUfsLinkEventBits) ? hostLinkEventScan () : 0;
  if (gSlotEpoch[slot.index] != __atomic_load_n (&gRecover.epoch, __ATOMIC_ACQUIRE)) synthetic |= kUfsSyntheticRequeue;
  return synthetic;
}

// The first command after the link idled past the auto-hibernate timer (it pays the controller's Hibern8 exit).
static bool hostRecoverCold (void)
{
  const uint64_t idle = __atomic_load_n (&gRecover.idleTicks, __ATOMIC_RELAXED);
  if (!idle || __atomic_load_n (&gOutstanding, __ATOMIC_RELAXED)) return false;
  return mach_absolute_time () - __atomic_load_n (&gRecover.idleSince, __ATOMIC_RELAXED) >= idle;
}
static void hostRecoverCompleted (const UfsSlot &slot, uint32_t bytes, bool cold, uint64_t waited, uint64_t lastPoll, uint32_t remaining)
{
  if (!hostRecoverArmed ()) return;
  // Non-FUA writes since the last SYNCHRONIZE CACHE (what a host reset's device init may lose): the line of a host reset says so.
  if (slot.ucd[0] == 1 && slot.ucd[16] == 0x2a && !(slot.ucd[17] & 0x08)) recoverBump (gRecover.unsyncedWrites);
  else if (slot.ucd[0] == 1 && slot.ucd[16] == 0x35) __atomic_store_n (&gRecover.unsyncedWrites, uint64_t (0), __ATOMIC_RELAXED);
  if (!__atomic_load_n (&gRecover.idleTicks, __ATOMIC_RELAXED)) return;
  if (!remaining) __atomic_store_n (&gRecover.idleSince, lastPoll, __ATOMIC_RELAXED);
  // The cold command is the controller's own auto Hibern8 exit (the link entered before it: this controller runs the auto path with
  // no UIC command and never latches IS.UHES/UHXS, AHIT-H8.md §3): count the exit and the entry that preceded it, every command
  // counted, not just the small data ones (before the gate below). The IS-bit scan and the error rule stay as they are.
  if (cold) { recoverBump (gRecover.ah8ExitsInferred); recoverBump (gRecover.ah8EntersInferred); }
  // The latency the exit adds: data commands of at most 16 KiB only (cold against warm of the same kind; 4 KiB reads dominate).
  if (!bytes || bytes > 16384) return;
  if (cold) {
    recoverBump (gRecover.cold);
    recoverBump (gRecover.coldTicks, waited);
    uint64_t max = recoverRead (gRecover.coldMaxTicks);
    while (waited > max && !__atomic_compare_exchange_n (&gRecover.coldMaxTicks, &max, waited, false, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) { }
  } else {
    recoverBump (gRecover.warm);
    recoverBump (gRecover.warmTicks, waited);
  }
}

// ---- UIC commands -------------------------------------------------------------------------------------------------------
// One UIC command (UICCMD 0x90, UCMDARG1..3 0x94..0x9c; under gHost.lock): UCCS and a zero result, then `follow` (UPMS for a power
// mode change) with HCS.UPMCRS = PWR_LOCAL. *value: UCMDARG3 afterwards (a GET's attribute value).
static bool hostUic (uint32_t command, uint32_t arg1, uint32_t arg3, uint32_t *value, uint32_t follow, const char **why)
{
  if (!hostWaitRegister (0x30, 8, 8)) { *why = "UIC not ready"; return false; }
  hostWrite (0x20, kIsUccs | follow);
  hostWrite (0x94, arg1);
  hostWrite (0x98, 0);
  hostWrite (0x9c, arg3);
  hostWrite (0x90, command);
  bool done = hostWaitRegister (0x20, kIsUccs, kIsUccs, 500);
  const uint32_t result = read32 (gHost.hc, 0x98) & 0xff;
  if (done && !result && follow && !(read32 (gHost.hc, 0x20) & kUfsFatalStatus)) done = hostWaitRegister (0x20, follow, follow, 500);
  const uint32_t is = read32 (gHost.hc, 0x20);
  if (value) *value = read32 (gHost.hc, 0x9c);
  hostWrite (0x20, kIsUccs | follow);
  if (!done) { *why = "UIC command timed out"; return false; }
  if (result) { *why = "UIC command refused"; return false; }
  if (is & kUfsFatalStatus) { *why = "fatal status during a UIC command"; return false; }
  if (follow && ((read32 (gHost.hc, 0x30) >> 8) & 7) != 1) { *why = "power mode change not PWR_LOCAL"; return false; }
  return true;
}
static bool dmeGet (uint16_t attr, uint32_t *value, const char **why, bool peer = false)
{
  return hostUic (peer ? 0x03 : 0x01, uint32_t (attr) << 16, 0, value, 0, why);
}
static bool dmeSet (uint16_t attr, uint32_t value, const char **why, bool peer = false, uint32_t follow = 0)
{
  return hostUic (peer ? 0x04 : 0x02, uint32_t (attr) << 16, value, nullptr, follow, why);
}

// Taken once, with the link active and nothing auto-hibernated yet (AHIT 0): under gHost.lock.
static void hostRecoverSnapshot (void)
{
  if (gSnap.taken || !gHost.hc) return;
  IOLockLock (gHost.lock);
  UfsLinkSnapshot s;
  const char *why = "";
  for (unsigned i = 0; i < kSnapVendors; ++i) s.vendor[i] = read32 (gHost.hc, kSnapVendor[i]);
  for (unsigned i = 0; i < kSnapLocals; ++i) if (dmeGet (kSnapLocal[i].id, &s.local[i], &why)) s.localOk |= 1U << i;
  for (unsigned i = 0; i < kSnapPeers; ++i) if (dmeGet (kSnapPeer[i], &s.peer[i], &why, true)) s.peerOk |= 1U << i;
  s.taken = true;
  gSnap = s;
  IOLockUnlock (gHost.lock);
  hostPowerLog ("recover: link snapshot for a host reset: %u of %u local and %u of %u device attributes read; tx gear %u rx gear %u "
                "pwrmode %02x series %u; CFG1 %08x AH8_CFG %08x", unsigned (__builtin_popcount (s.localOk)), kSnapLocals,
                unsigned (__builtin_popcount (s.peerOk)), kSnapPeers, s.local[7], s.local[8], s.local[kSnapLocals - 1], s.local[13],
                s.vendor[4], s.vendor[7]);
}

// ---- Tier 1: the link --------------------------------------------------------------------------------------------------
// The recovery's own slot: the panic's (never pooled) when there are several, else slot 0 with its waiting command saved around.
static UfsSlot recoverSlot (void) { return ufsSlot (gSlotCount > 1 ? gSlotCount - 1 : 0); }
alignas (64) static uint8_t gRecoverSave[32 + kUcdStride];

static bool hostRecoverLink (const char **step, const char **why)
{
  IOLockLock (gHost.lock);
  *step = "auto-hibernate off";
  hostWrite (0x18, 0);
  if (read32 (gHost.hc, 0x18)) { *why = "AHIT did not read back 0"; IOLockUnlock (gHost.lock); return false; }
  *step = "doorbells cleared";
  const uint32_t db = read32 (gHost.hc, 0x58);
  if (db) {
    hostWrite (0x5c, ~db);
    if (!hostWaitRegister (0x58, db, 0, 100)) { *why = "UTRLCLR did not clear the doorbells"; IOLockUnlock (gHost.lock); return false; }
  }
  hostWrite (0x20, kUfsLinkEventBits | kIsUccs | kIsUpms | 1U);
  hostUicErrorsRead ();
  *step = "Hibern8 exit";
  uint32_t tx = 0xffffffff;
  for (unsigned attempt = 0; attempt < 3; ++attempt) {
    if (!dmeGet (0x41, &tx, why)) tx = 0xffffffff;
    gRecover.lastTx = tx;
    if (tx != 0xffffffff && tx != kTxHibern8) break;
    if (attempt) IOSleep (attempt == 1 ? 1 : 10);
    hostWrite (0x20, kIsUhxs | kIsUhes);
    if (!hostLinkCommand (0x18, 0, why)) continue;
  }
  if (tx == 0xffffffff || tx == kTxHibern8) {
    if (tx == kTxHibern8) *why = "TX lane 0 still in HIBERN8 after three exits";
    IOLockUnlock (gHost.lock);
    return false;
  }
  IOLockUnlock (gHost.lock);
  *step = "NOP OUT";
  for (unsigned attempt = 0; attempt < 2; ++attempt)
    if (hostNopOn (recoverSlot (), 50000) == kIOReturnSuccess) return true;
  *why = "no NOP IN";
  return false;
}

// ---- Tier 2: host reset ------------------------------------------------------------------------------------------------
static bool hostRecoverReset (const char **step, const char **why)
{
  if (!gSnap.taken) { *step = "snapshot"; *why = "no link snapshot (auto-hibernate never went on)"; return false; }
  const UfsSlot slot = recoverSlot ();
  IOLockLock (gHost.lock);
  *step = "host controller disable";
  hostWrite (0x24, 0);
  hostWrite (0x18, 0);
  hostWrite (0x60, 0);
  hostWaitRegister (0x60, 1, 0, 10);
  hostWrite (0x34, 0);
  if (!hostWaitRegister (0x34, 1, 0, 100)) { *why = "HCE did not read 0"; IOLockUnlock (gHost.lock); return false; }
  *step = "host controller enable";
  hostWrite (0x34, 1);
  if (!hostWaitRegister (0x34, 1, 1, 100) || !hostWaitRegister (0x30, 8, 8, 100)) {
    *why = "HCE or UIC ready did not come"; IOLockUnlock (gHost.lock); return false;
  }
  *step = "vendor registers";
  for (unsigned i = 0; i < kSnapVendors; ++i)
    if (read32 (gHost.hc, kSnapVendor[i]) != gSnap.vendor[i]) hostWrite (kSnapVendor[i], gSnap.vendor[i]);
  *step = "UniPro attributes before the link start-up";
  for (unsigned i = 0; i < kSnapLocals; ++i)
    if (kSnapLocal[i].phase == 0 && (gSnap.localOk >> i & 1) && !dmeSet (kSnapLocal[i].id, gSnap.local[i], why)) {
      IOLockUnlock (gHost.lock); return false;
    }
  *step = "link start-up";
  bool up = false;
  for (unsigned attempt = 0; attempt < 3 && !up; ++attempt) {
    hostWrite (0x20, read32 (gHost.hc, 0x20));
    up = hostUic (0x16, 0, 0, nullptr, 0, why) && hostWaitRegister (0x30, 1, 1, 10);
    if (!up && attempt < 2) IOSleep (5);
  }
  if (!up) { if (!**why) *why = "no device present"; IOLockUnlock (gHost.lock); return false; }
  hostWrite (0x20, kIsUlss | kUfsLinkEventBits);
  hostUicErrorsRead ();
  {
    const uint32_t ah8 = gAh8Clk ? (gSnap.vendor[7] | 0x3cU) : gSnap.vendor[7];
    if (read32 (gHost.hc, 0xfc) != ah8) hostWrite (0xfc, ah8);
  }
  *step = "tuning";
  for (unsigned i = 0; i < kSnapLocals; ++i)
    if (kSnapLocal[i].phase == 1 && (gSnap.localOk >> i & 1)) dmeSet (kSnapLocal[i].id, gSnap.local[i], why);
  for (unsigned i = 0; i < kSnapPeers; ++i)
    if (gSnap.peerOk >> i & 1) dmeSet (kSnapPeer[i], gSnap.peer[i], why, true);
  *step = "power mode";
  uint32_t gear = 0;
  for (unsigned i = 0; i < kSnapLocals; ++i) {
    if (kSnapLocal[i].phase != 2 || !(gSnap.localOk >> i & 1)) continue;
    const uint16_t id = kSnapLocal[i].id;
    if (id == kAttrTxGear) gear = gSnap.local[i];
    if (id == kAttrPwrMode || id == kAttrAdapt) continue;
    if (!dmeSet (id, gSnap.local[i], why)) { IOLockUnlock (gHost.lock); return false; }
  }
  // HS-G4 and above train with an initial adapt, lower gears with none (Linux ufshcd_dme_configure_adapt: PA_INITIAL_ADAPT 1,
  // PA_NO_ADAPT 3), whatever the snapshot read.
  if (gear && !dmeSet (kAttrAdapt, gear >= 4 ? 1U : 3U, why)) { IOLockUnlock (gHost.lock); return false; }
  if (gSnap.localOk >> (kSnapLocals - 1) & 1) {
    if (!dmeSet (kAttrPwrMode, gSnap.local[kSnapLocals - 1], why, false, kIsUpms)) { IOLockUnlock (gHost.lock); return false; }
    uint32_t tx = 0, rx = 0;
    if (!dmeGet (kAttrTxGear, &tx, why) || !dmeGet (kAttrRxGear, &rx, why) || tx != gSnap.local[7] || rx != gSnap.local[8]) {
      *why = "the gears did not come back"; IOLockUnlock (gHost.lock); return false;
    }
  }
  *step = "request list";
  const bool listed = hostStartQueue (why);
  IOLockUnlock (gHost.lock);
  if (!listed) return false;
  *step = "NOP OUT";
  bool nop = false;
  for (unsigned attempt = 0; attempt < 5 && !nop; ++attempt) {
    if (attempt) IOSleep (10);
    nop = hostNopOn (slot, 50000) == kIOReturnSuccess;
  }
  if (!nop) { *why = "no NOP IN"; return false; }
  *step = "fDeviceInit";
  uint32_t flag = 1;
  if (hostQueryOn (slot, 0x06, 0x01, 0, &flag) != kIOReturnSuccess) { *why = "SET FLAG fDeviceInit failed"; return false; }
  for (unsigned ms = 0;; ms += 10) {
    if (hostQueryOn (slot, 0x05, 0x01, 0, &flag) != kIOReturnSuccess) { *why = "READ FLAG fDeviceInit failed"; return false; }
    if (!flag) break;
    if (ms >= 1500) { *why = "fDeviceInit did not clear in 1.5 s"; return false; }
    IOSleep (10);
  }
  *step = "device power mode";
  uint32_t power = 0;
  if (hostQueryOn (slot, 0x03, 0x02, 0, &power) == kIOReturnSuccess && (power & 0xff) != 0x11) {
    uint8_t ssu[6] = { 0x1b, 0, 0, 0, 0x10, 0 };
    uint32_t scsi = 0;
    if (hostScsiDir (slot, 0xd0, ssu, 6, 0, 0, 500000, &scsi) != kIOReturnSuccess) { *why = "START STOP UNIT failed"; return false; }
  }
  *step = "unit attention";
  const uint32_t luns = __atomic_load_n (&gLunsAnswered, __ATOMIC_RELAXED) | 1U;
  for (unsigned lun = 0; lun < 8; ++lun) {
    if (!(luns >> lun & 1)) continue;
    uint8_t tur[6] = {};
    uint32_t scsi = 0;
    IOReturn status = kIOReturnNotReady;
    for (unsigned attempt = 0; attempt < 3 && status != kIOReturnSuccess; ++attempt)
      status = hostScsiDir (slot, static_cast<uint8_t> (lun), tur, 6, 0, 0, 200000, &scsi);
    if (status != kIOReturnSuccess && lun == 0) { *why = "LUN 0 not ready"; return false; }
  }
  *step = "WriteBooster";
  for (unsigned k = 0; k < 3; ++k) {
    if (!(gRecover.wbFlags >> k & 1)) continue;
    uint32_t v = 0;
    hostQueryOn (slot, 0x06, kRecoverWbFlags[k], 0, &v);
  }
  return true;
}

// ---- The recovery ------------------------------------------------------------------------------------------------------
static void hostAhitRuntimeApply (void)
{
  const uint32_t ahit = gPower.ahitRuntime;
  __atomic_store_n (&gRecover.idleTicks, ahit ? recoverTicks (ufsAhitMicros (ahit)) : 0, __ATOMIC_RELAXED);
  __atomic_store_n (&gRecover.idleSince, mach_absolute_time (), __ATOMIC_RELAXED);
  hostRecoverAhitChanged (ufsAhitMicros (ahit));
}

// Run by exactly one thread (gRecover.running, owner = it). `timedOut`: a command found no completion in its time; `seen`: the IS bits
// its poll saw (synthetic ones included). forceTier 1 / 2: the test entry (machdep.native_ufs_recover_test). true: the link is usable.
static bool hostRecoverRun (const char *reason, bool timedOut, uint32_t seen, unsigned forceTier = 0)
{
  const uint64_t t0 = mach_absolute_time ();
  const unsigned number = static_cast<unsigned> (__atomic_add_fetch (&gRecover.recoveries, 1, __ATOMIC_RELAXED));
  hostGateClose ();
  const UfsSlot rslot = recoverSlot ();
  if (gSlotCount > 1 && __atomic_exchange_n (&gPanicSlotBusy, true, __ATOMIC_ACQUIRE)) {
    hostPowerLog ("recover %u: %s: the panic path holds the recovery slot; nothing touched", number, reason);
    hostGateOpen ();
    return false;
  }
  const uint32_t is = read32 (gHost.hc, 0x20), hcs = read32 (gHost.hc, 0x30), db = read32 (gHost.hc, 0x58);
  gRecover.lastIs = is; gRecover.lastHcs = hcs; gRecover.lastDb = db; gRecover.lastWhy = reason;
  const bool broke = hostUicErrorsRead ();
  uint32_t tx = 0xffffffff;
  {
    const char *why = "";
    IOLockLock (gHost.lock);
    if (!dmeGet (0x41, &tx, &why)) tx = 0xffffffff;
    IOLockUnlock (gHost.lock);
  }
  gRecover.lastTx = tx;
  const bool fatal = ((is | seen) & kUfsFatalStatus) != 0;
  const uint32_t kind = broke ? uint32_t (kBreakUic) : __atomic_exchange_n (&gRecover.breakKind, uint32_t (kBreakNone), __ATOMIC_RELAXED);
  const bool suspect = (seen & kUfsSyntheticBroken) && (kind == kBreakExit || kind == kBreakEnter);
  bool ok = false;
  const char *tier = "none", *step = "", *why = "";
  // A suspect event with the link up and no fatal status: the commands in flight get kHealMs to finish by themselves.
  if (!forceTier && !timedOut && !fatal && suspect && tx != kTxHibern8) {
    if (hostWaitRegister (0x58, db, 0, kHealMs)) {
      const uint64_t healed = __atomic_add_fetch (&gRecover.healed, 1, __ATOMIC_RELAXED);
      gRecover.lastTier = "healed";
      if (gSlotCount > 1) __atomic_store_n (&gPanicSlotBusy, false, __ATOMIC_RELEASE);
      const bool countOnly = ++gRecover.healRun >= kHealLimit;
      if (countOnly) __atomic_store_n (&gRecover.ah8CountOnly, true, __ATOMIC_RELAXED);
      if (healed <= 3 || !(healed % 100) || countOnly)
        hostPowerLog ("recover %u: %s (IS %08x HCS %08x DB %08x TX %x): link up, the commands finished by themselves; nothing reset "
                      "(%llu so far)%s", number, reason, is, hcs, db, tx, (unsigned long long) healed,
                      countOnly ? "; the rule misreads this controller: auto-hibernate events are counted only from now on" : "");
      hostGateOpen ();
      return true;
    }
  }
  // From here the commands in flight lose their doorbells: their waiters ring them again after the recovery.
  gRecover.healRun = 0;
  const uint32_t abandoned = __atomic_load_n (&gOutstanding, __ATOMIC_ACQUIRE) & ~(gSlotCount > 1 ? rslot.bit : 0U);
  gRecover.lastAbandoned = abandoned;
  __atomic_add_fetch (&gRecover.epoch, 1U, __ATOMIC_SEQ_CST);
  hostRecoverIrq (false);
  if (gSlotCount == 1) { memcpy (gRecoverSave, rslot.utrd, 32); memcpy (gRecoverSave + 32, rslot.ucd, kUcdStride); }
  const uint32_t mode = __atomic_load_n (&gRecover.mode, __ATOMIC_RELAXED);
  const bool linkTier = forceTier ? forceTier == 1 :
                        mode >= kRecoverLink && !fatal && (tx == kTxHibern8 || (suspect && kind == kBreakExit));
  const uint64_t unsynced = recoverRead (gRecover.unsyncedWrites);
  if (linkTier) {
    tier = "link";
    ok = hostRecoverLink (&step, &why);
    if (ok) recoverBump (gRecover.linkOk);
    else hostPowerLog ("recover %u: link tier FAILED at %s: %s (IS %08x HCS %08x TX %x)%s", number, step, why, read32 (gHost.hc, 0x20),
                       read32 (gHost.hc, 0x30), gRecover.lastTx, forceTier == 1 ? "" : "; host reset next");
  }
  if (!ok && (forceTier ? forceTier == 2 : mode >= kRecoverReset)) {
    tier = "host reset";
    for (unsigned attempt = 0; attempt < 2 && !ok; ++attempt) {
      if (attempt) IOSleep (100);
      step = ""; why = "";
      ok = hostRecoverReset (&step, &why);
      if (!ok) hostPowerLog ("recover %u: host reset attempt %u of 2 FAILED at %s: %s (IS %08x HCS %08x HCE %08x)", number, attempt + 1,
                             step, why, read32 (gHost.hc, 0x20), read32 (gHost.hc, 0x30), read32 (gHost.hc, 0x34));
    }
    if (ok) recoverBump (gRecover.resetOk);
  }
  if (gSlotCount == 1) {
    memcpy (rslot.utrd, gRecoverSave, 32);
    memcpy (rslot.ucd, gRecoverSave + 32, kUcdStride);
    cacheCivac (rslot.ucd, kUcdStride);
  }
  __atomic_and_fetch (&gOutstanding, ~rslot.bit, __ATOMIC_RELEASE);
  if (gSlotCount > 1) __atomic_store_n (&gPanicSlotBusy, false, __ATOMIC_RELEASE);
  gRecover.lastTier = ok ? tier : "failed";
  gRecover.lastUs = hostPowerMicros (mach_absolute_time () - t0);
  if (ok) {
    // The stop rule: kAutoOffRecoveries recoveries within kAutoOffWindowS with auto-hibernate on turn it off (the test entry's
    // forced recoveries do not count).
    bool stop = false;
    if (gPower.ahitRuntime && !forceTier) {
      const uint64_t now = mach_absolute_time ();
      if (!gRecover.windowCount || now - gRecover.windowStart > recoverTicks (uint64_t (kAutoOffWindowS) * 1000000)) {
        gRecover.windowStart = now; gRecover.windowCount = 0;
      }
      stop = ++gRecover.windowCount >= kAutoOffRecoveries;
    }
    if (stop) {
      gPower.ahitRuntime = 0;
      recoverBump (gRecover.autoOff);
      hostAhitRuntimeApply ();
    }
    IOLockLock (gHost.lock);
    hostWrite (0x18, gPower.ahitRuntime);
    IOLockUnlock (gHost.lock);
    gHost.poisoned = false;
    gHost.ready = true;
    hostRecoverIrq (true);
    hostPowerLog ("recover %u: %s%s (IS %08x HCS %08x DB %08x TX %x UIC %08x/%08x/%08x/%08x/%08x): %s in %llu us, %u commands rung "
                  "again%s%s", number, reason, timedOut ? " (timeout)" : "", is, hcs, db, tx, gRecover.lastUec[0], gRecover.lastUec[1],
                  gRecover.lastUec[2], gRecover.lastUec[3], gRecover.lastUec[4], tier, (unsigned long long) gRecover.lastUs,
                  unsigned (__builtin_popcount (abandoned)),
                  stop ? "; auto-hibernate OFF (stop rule: recoveries within 10 min; machdep.native_ufs_ahit turns it on again)" : "",
                  !strcmp (tier, "host reset") && unsynced ? "; non-FUA writes acknowledged since the last cache sync may be lost "
                                                              "(the device was re-initialised)" : "");
  } else {
    recoverBump (gRecover.failed);
    gHost.poisoned = true;
    gHost.ready = false;
    hostPowerLog ("recover %u: %s (IS %08x HCS %08x DB %08x TX %x) NOT recovered (%s: %s at %s): the transport is quarantined as "
                  "before; %u commands fail", number, reason, is, hcs, db, tx, tier, why, step, unsigned (__builtin_popcount (abandoned)));
  }
  hostGateOpen ();
  return ok;
}

// The entry of a failed wait: the first thread runs the recovery, the others wait for it; then the command is rung again (its doorbell
// was taken away), polled again (nothing was reset), or failed (the transport is quarantined).
static UfsRecoverEnd hostRecoverJoin (const UfsSlot &slot, uint32_t seen, bool timedOut, uint64_t *deadline)
{
  if (gHostPanic || !hostRecoverArmed () || hostRecoverOwn () || !hostRecoverCanBlock ()) return UfsRecoverEnd::Fail;
  const uint32_t mine = gSlotEpoch[slot.index];
  IOLockLock (gRecoverLock);
  const uint32_t seq = gRecover.seq;
  while (gRecover.running) IOLockSleep (gRecoverLock, &gRecover.running, THREAD_UNINT);
  if (hostShuttingDown ()) { IOLockUnlock (gRecoverLock); return UfsRecoverEnd::Fail; }
  if (!gHost.poisoned && gRecover.seq == seq && __atomic_load_n (&gRecover.epoch, __ATOMIC_SEQ_CST) == mine) {
    __atomic_store_n (&gRecover.owner, hostRecoverSelf (), __ATOMIC_RELEASE);
    __atomic_store_n (&gRecover.running, true, __ATOMIC_RELEASE);
    IOLockUnlock (gRecoverLock);
    const char *reason = timedOut ? "command timeout" : (seen & kUfsFatalStatus) ? "fatal status" :
                         (seen & kUfsSyntheticBroken) ? (gRecover.breakKind == kBreakExit ? "auto-hibernate exit error" :
                                                         gRecover.breakKind == kBreakEnter ? "auto-hibernate enter error" : "UIC error") :
                         "link error";
    hostRecoverRun (reason, timedOut, seen);
    IOLockLock (gRecoverLock);
    __atomic_store_n (&gRecover.running, false, __ATOMIC_RELEASE);
    __atomic_store_n (&gRecover.owner, uintptr_t (0), __ATOMIC_RELEASE);
    ++gRecover.seq;
    IOLockWakeup (gRecoverLock, &gRecover.running, false);
  }
  const uint32_t epoch = __atomic_load_n (&gRecover.epoch, __ATOMIC_SEQ_CST);
  IOLockUnlock (gRecoverLock);
  if (gHost.poisoned) return UfsRecoverEnd::Fail;
  if (epoch != mine) {
    if (!hostReissue (slot, deadline)) return UfsRecoverEnd::Fail;
    recoverBump (gRecover.requeued);
    return UfsRecoverEnd::Requeue;
  }
  clock_interval_to_deadline (gSlotTimeoutUs[slot.index], kMicrosecondScale, deadline);
  recoverBump (gRecover.repolled);
  return UfsRecoverEnd::Repoll;
}

// An operation that must run alone (a recovery without a command, an AHIT change, the test): false when another one runs.
static bool hostRecoverOpBegin (bool wait)
{
  IOLockLock (gRecoverLock);
  if (gRecover.running && !wait) { IOLockUnlock (gRecoverLock); return false; }
  while (gRecover.running) IOLockSleep (gRecoverLock, &gRecover.running, THREAD_UNINT);
  if (hostShuttingDown ()) { IOLockUnlock (gRecoverLock); return false; }
  __atomic_store_n (&gRecover.owner, hostRecoverSelf (), __ATOMIC_RELEASE);
  __atomic_store_n (&gRecover.running, true, __ATOMIC_RELEASE);
  IOLockUnlock (gRecoverLock);
  return true;
}
static void hostRecoverOpEnd (void)
{
  IOLockLock (gRecoverLock);
  __atomic_store_n (&gRecover.running, false, __ATOMIC_RELEASE);
  __atomic_store_n (&gRecover.owner, uintptr_t (0), __ATOMIC_RELEASE);
  ++gRecover.seq;
  IOLockWakeup (gRecoverLock, &gRecover.running, false);
  IOLockUnlock (gRecoverLock);
}

// A fault found before a command is built (hostIssue, hostClearUcd): recovered (or waited for), then the caller checks again.
static bool hostRecoverFault (const UfsSlot &, const char *why)
{
  if (gHostPanic || !hostRecoverArmed () || hostRecoverOwn () || !hostRecoverCanBlock ()) return false;
  IOLockLock (gRecoverLock);
  const uint32_t seq = gRecover.seq;
  IOLockUnlock (gRecoverLock);
  if (!hostRecoverOpBegin (true)) return false;
  bool ok = !gHost.poisoned;
  if (gRecover.seq == seq && ok) ok = hostRecoverRun (why, true, read32 (gHost.hc, 0x20));
  hostRecoverOpEnd ();
  return ok && !gHost.poisoned;
}

// The wake of a system sleep could not bring the link back with its exits (RootPower.h): one host reset before the panic.
static bool hostRecoverResumeReset (void)
{
  if (gHostPanic || !hostRecoverArmed () || __atomic_load_n (&gRecover.mode, __ATOMIC_RELAXED) < kRecoverReset || !gSnap.taken) return false;
  if (!hostRecoverOpBegin (false)) return false;
  const bool wasPoisoned = gHost.poisoned;
  gHost.poisoned = false;
  const bool ok = hostRecoverRun ("the wake's Hibern8 exits failed", true, read32 (gHost.hc, 0x20), 2);
  if (!ok) gHost.poisoned = true;
  else if (wasPoisoned) gHost.ready = true;
  hostRecoverOpEnd ();
  return ok;
}

// ---- The live switches -------------------------------------------------------------------------------------------------
// After auto-hibernate went on (the boot argument's hostAutoHibernateStart or the sysctl): recovery armed, the idle rule running.
static void hostRecoverAhitStarted (void)
{
  if (!gPower.ahitRuntime) return;
  __atomic_store_n (&gRecover.everAhit, true, __ATOMIC_RELAXED);
  hostAhitRuntimeApply ();
}

// machdep.native_ufs_ahit: 0 off, else the idle time in ms (1..100000). 0 or an errno value.
static int hostAhitSet (uint32_t ms)
{
  if (!gHost.ready || gHost.poisoned || gHostPanic) return 5;            // EIO
  if (gPower.state != UfsPower::On || gHostHeld) return 16;             // EBUSY: a system sleep
  if (ms) {
    if (!(read32 (gHost.hc, 0x00) & (1U << 23))) return 45;            // ENOTSUP: no AUTOH8
    // 1..9 ms too (the boot argument starts at 10): Android runs this unit at 5 ms (1 ms steps, AHIT scale 3).
    const uint32_t ahit = ms && ms < kAhitMinMs ? (3U << 10) | ms : ufsAhitEncode (ms);
    if (!ahit) return 22;                                                // EINVAL
    if (!hostRecoverOpBegin (false)) return 16;
    if (!gPower.ahitRuntime) hostRecoverSnapshot ();
    IOLockLock (gHost.lock);
    hostWrite (0x18, ahit);
    const uint32_t back = read32 (gHost.hc, 0x18);
    if (back != ahit) hostWrite (0x18, gPower.ahitRuntime);
    IOLockUnlock (gHost.lock);
    if (back != ahit) {
      hostRecoverOpEnd ();
      hostPowerLog ("auto-hibernate: machdep.native_ufs_ahit=%u refused: AHIT %08x read back %08x", ms, ahit, back);
      return 5;
    }
    gPower.ahitRuntime = ahit;
    gRecover.windowCount = 0;
    hostRecoverAhitStarted ();
    hostRecoverOpEnd ();
    hostPowerLog ("auto-hibernate: on (machdep.native_ufs_ahit=%u): AHIT %08x, Hibern8 after %llu ms idle; recovery %s (mode %u)", ms,
                  ahit, (unsigned long long) (ufsAhitMicros (ahit) / 1000), hostRecoverArmed () ? "armed" : "off", gRecover.mode);
    return 0;
  }
  if (!gPower.ahitRuntime && !read32 (gHost.hc, 0x18)) return 0;
  if (!hostRecoverOpBegin (false)) return 16;
  // No doorbell until the link is known active: a link the timer hibernated stays in Hibern8 with AHIT 0 (UFSHCI).
  hostGateClose ();
  IOLockLock (gHost.lock);
  hostWrite (0x18, 0);
  gPower.ahitRuntime = 0;
  hostAhitRuntimeApply ();
  uint32_t tx = 0xffffffff;
  const char *why = "";
  bool exited = true;
  if (!__atomic_load_n (&gOutstanding, __ATOMIC_ACQUIRE) && dmeGet (0x41, &tx, &why) && tx == kTxHibern8) {
    hostWrite (0x20, kIsUhxs | kIsUhes);
    exited = hostLinkCommand (0x18, 0, &why) && dmeGet (0x41, &tx, &why) && tx != kTxHibern8;
  }
  IOLockUnlock (gHost.lock);
  hostGateOpen ();
  hostRecoverOpEnd ();
  hostPowerLog ("auto-hibernate: off (machdep.native_ufs_ahit=0)%s", exited ? "" : "; the link did not leave Hibern8 (the next command recovers it)");
  return 0;
}

// machdep.native_ufs_recover_test: 1 the link tier now, 2 a host reset now (with nothing in flight: the queue is held up to 1 s).
static int hostRecoverTest (unsigned tier)
{
  if (tier != 1 && tier != 2) return 22;
  if (!gHost.ready || gHost.poisoned || gHostPanic || gPower.state != UfsPower::On || gHostHeld) return 16;
  if (tier == 2 && !gSnap.taken) hostRecoverSnapshot ();
  if (!hostRecoverOpBegin (false)) return 16;
  hostGateClose ();
  bool idle = false;
  for (unsigned ms = 0; ms <= 1000 && !(idle = !__atomic_load_n (&gOutstanding, __ATOMIC_ACQUIRE)); ++ms) IOSleep (1);
  if (!idle) { hostGateOpen (); hostRecoverOpEnd (); return 16; }
  // the gate stays closed into the recovery (its close is idempotent), so nothing is rung in between
  recoverBump (gRecover.tests);
  const bool ok = hostRecoverRun (tier == 1 ? "test: link tier" : "test: host reset", false, 0, tier);
  hostRecoverOpEnd ();
  return ok ? 0 : 5;
}

// UFS_AH8_CFG's hardware clock control (ufs-qcom sets it when the controller has auto-hibernate): the controller gates the system,
// ICE, UniPro and aux clock requests while the link is in Hibern8. 0 the boot firmware's value, 1 the four bits set.
static int hostAh8ClockSet (uint32_t on)
{
  if (on > 1) return 22;
  if (!gHost.ready || gHost.poisoned) return 5;
  if (!gSnap.taken) hostRecoverSnapshot ();
  IOLockLock (gHost.lock);
  const uint32_t value = on ? (gSnap.vendor[7] | 0x3cU) : gSnap.vendor[7];
  hostWrite (0xfc, value);
  IOLockUnlock (gHost.lock);
  gAh8Clk = on;   // a host reset restores the boot firmware's value and then applies the switch again
  return 0;
}

// One line of state (machdep.native_ufs_ahit_stats). `tx`: TX lane 0's FSM read just now (0xffffffff: not read).
template <class Micros>
static int hostRecoverFormat (char *line, size_t size, uint32_t tx, Micros &&micros)
{
  const UfsRecoverState &r = gRecover;
  const uint64_t cold = recoverRead (r.cold), warm = recoverRead (r.warm);
  return snprintf (line, size, "ahit_ms=%llu ahit=%08x ah8_cfg=%08x ah8_clk=%u tx=%x h8_enter=%llu h8_exit=%llu ah8_errors=%llu "
                   "uic_errors=%llu uic_broken=%llu ah8_count_only=%u recover=%u armed=%u snapshot=%u recoveries=%llu healed=%llu link_ok=%llu reset_ok=%llu "
                   "failed=%llu requeued=%llu repolled=%llu auto_off=%llu tests=%llu last=%s last_why=%s last_us=%llu last_is=%08x "
                   "last_hcs=%08x last_db=%08x last_tx=%x last_uec=%08x/%08x/%08x/%08x/%08x cold=%llu cold_mean_us=%llu cold_max_us=%llu "
                   "warm=%llu warm_mean_us=%llu ah8_enters_inferred=%llu ah8_exits_inferred=%llu tx_fsm=%x",
                   (unsigned long long) (ufsAhitMicros (gPower.ahitRuntime) / 1000), read32 (gHost.hc, 0x18), read32 (gHost.hc, 0xfc),
                   gAh8Clk, tx, (unsigned long long) recoverRead (r.h8Enter), (unsigned long long) recoverRead (r.h8Exit),
                   (unsigned long long) recoverRead (r.ah8Errors), (unsigned long long) recoverRead (r.uicErrors),
                   (unsigned long long) recoverRead (r.uicBroken), r.ah8CountOnly ? 1U : 0U, r.mode, hostRecoverArmed () ? 1U : 0U, gSnap.taken ? 1U : 0U,
                   (unsigned long long) recoverRead (r.recoveries), (unsigned long long) recoverRead (r.healed),
                   (unsigned long long) recoverRead (r.linkOk), (unsigned long long) recoverRead (r.resetOk),
                   (unsigned long long) recoverRead (r.failed), (unsigned long long) recoverRead (r.requeued),
                   (unsigned long long) recoverRead (r.repolled), (unsigned long long) recoverRead (r.autoOff),
                   (unsigned long long) recoverRead (r.tests), r.lastTier, r.lastWhy, (unsigned long long) r.lastUs, r.lastIs, r.lastHcs,
                   r.lastDb, r.lastTx, r.lastUec[0], r.lastUec[1], r.lastUec[2], r.lastUec[3], r.lastUec[4], (unsigned long long) cold,
                   (unsigned long long) (cold ? micros (recoverRead (r.coldTicks)) / cold : 0),
                   (unsigned long long) micros (recoverRead (r.coldMaxTicks)), (unsigned long long) warm,
                   (unsigned long long) (warm ? micros (recoverRead (r.warmTicks)) / warm : 0),
                   (unsigned long long) recoverRead (r.ah8EntersInferred), (unsigned long long) recoverRead (r.ah8ExitsInferred), tx);
}
