// SPDX-License-Identifier: BSD-2-Clause-Patent
// Shared production command path. Included inside the root transport namespace.
// The host harness replaces only MMIO, DMA synchronization, clock and lock primitives.
// UniXNU-piano: timing of the command path for native-ufs-perf=1 (the port's hostPerfNow/hostPerfSpan/hostPerfDepth; hostPerfNow is 0
// and the others return at once while it is off, so nothing here changes what a command does). Kinds of span:
enum : unsigned {
  kUfsPerfTake,        // waiting for a command slot
  kUfsPerfClean,       // the data buffer's clean and invalidate before the doorbell
  kUfsPerfDevice,      // doorbell to the completion seen (the device's time plus the poll's granularity)
  kUfsPerfInval,       // the data buffer's invalidate after the completion
  kUfsPerfSlotCopy,    // memcpy out of the slot's data area (a read that did not qualify for zero copy)
  kUfsPerfCommand,     // one hostRead4k command through the slot's data area, retries included
  kUfsPerfCommandZc,   // one hostRead4k command straight into the caller's buffer (zero copy)
  kUfsPerfCommandDirect,   // one hostReadPrd command into a window client's physical pages (native-ufs-direct)
  kUfsPerfCommandKinds
};
// One command slot (RootTransportLayout.h): its request list entry, command descriptor and data area.
struct UfsSlot {
  unsigned index;
  uint32_t entry, bit;     // request list entry and its doorbell bit
  uint8_t *utrd, *ucd, *data;
  uint64_t ucdPhys, dataPhys;
};
// The geometry of every slot, set once at bring-up (hostSlotGeometry), and the request list's form: in a cached region (each entry
// cleaned and invalidated by its own line) or on its own write-combined page (no cache maintenance).
static UfsSlot gSlotGeom[kSlots];
static bool gListUncached = false;
static int8_t gEntrySlot[32] = { -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
                                 -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1 };
// Doorbell bits of the commands rung and not yet seen complete (read by the completion interrupt), and per slot the completions the
// interrupt has seen (what a waiting command sleeps on).
static volatile uint32_t gOutstanding = 0;
// UniXNU-piano 2026-11-29 (ufs-defaults): doorbell bits of commands nobody waits for until they are collected later (a pipelined write,
// hostStoreBegin with `detached`): auto spin's "in flight" leaves them out (hostCommandsWaited).
static volatile uint32_t gDetached = 0;
static inline uint32_t hostCommandsWaited ()
{
  return static_cast<uint32_t> (__builtin_popcount (__atomic_load_n (&gOutstanding, __ATOMIC_RELAXED) &
                                                    ~__atomic_load_n (&gDetached, __ATOMIC_RELAXED)));
}
static volatile uint32_t gSlotGen[kSlots] = {};

static void hostSlotGeometry (unsigned index, uint8_t *utrd, uint32_t entry, uint8_t *ucd, uint64_t ucdPhys, uint8_t *data,
                              uint64_t dataPhys)
{
  UfsSlot &slot = gSlotGeom[index];
  slot.index = index; slot.entry = entry; slot.bit = 1U << entry;
  slot.utrd = utrd; slot.ucd = ucd; slot.data = data; slot.ucdPhys = ucdPhys; slot.dataPhys = dataPhys;
  gEntrySlot[entry] = static_cast<int8_t> (index);
}

// Slots 0..count-1 of region A with the request list at its offset 0 (entry 2s).
static void hostSlotGeometryRegionA (unsigned count)
{
  for (unsigned e = 0; e < 32; ++e) gEntrySlot[e] = -1;
  gListUncached = false;
  for (unsigned s = 0; s < count && s < kRegionSlots; ++s)
    hostSlotGeometry (s, gHost.virt + ufsSlotUtrdOffset (s), ufsSlotEntry (s), gHost.virt + ufsSlotUcdOffset (s),
                      gHost.phys + ufsSlotUcdOffset (s), gHost.virt + ufsSlotDataOffset (s), gHost.phys + ufsSlotDataOffset (s));
}

static UfsSlot ufsSlot (unsigned index) { return gSlotGeom[index]; }

// ---- Link recovery hooks (UniXNU-piano 2026-11-29, ufs-ahit; RootRecover.h) ----------------------------------------------------
// Per slot: the recovery epoch its command was rung in (a recovery that takes the doorbells away starts a new one, and a command of
// an older epoch is rung again), its timeout (the requeue gets a fresh deadline) and, as a slot bit, whether it was rung after an
// idle gap long enough for auto-hibernate (its wait then includes the controller's Hibern8 exit: no spin, no service-time sample).
// Without NATIVE_UFS_RECOVER (other ports: the slot pool's and the Data disk's tests) every hook is the old path: nothing is gated,
// nothing recovers, a fault quarantines the transport as before.
static uint32_t gSlotEpoch[kSlots] = {};
static uint32_t gSlotTimeoutUs[kSlots] = {};
static volatile uint32_t gSlotCold = 0;
static volatile uint32_t gLunsAnswered = 0;     // bit n: LUN n answered a SCSI command
static constexpr unsigned kUfsRequeueMax = 3;   // rings of one command after its first: a fourth failure is final
enum class UfsRecoverEnd : uint8_t { Fail, Requeue, Repoll };
#if defined(NATIVE_UFS_RECOVER) && NATIVE_UFS_RECOVER
static bool hostRecoverArmed (void);
static bool hostRecoverOwn (void);                                   // this thread runs a recovery (its own commands pass the gate)
static uint32_t hostRecoverGateEnter (const UfsSlot &slot);          // waits while a recovery holds the doorbells; the epoch
static void hostRecoverGateLeave (void);
static bool hostRecoverFault (const UfsSlot &slot, const char *why);   // a fault before a command: true = recovered, check again
static UfsRecoverEnd hostRecoverJoin (const UfsSlot &slot, uint32_t seen, bool timedOut, uint64_t *deadline);
static uint32_t hostLinkEvents (const UfsSlot &slot, uint32_t is);   // synthetic IS bits (TransferPoll.h) for this poll
static bool hostRecoverCold (void);                                  // before a doorbell: the link has idled past the AHIT timer
static void hostRecoverCompleted (const UfsSlot &slot, uint32_t bytes, bool cold, uint64_t waited, uint64_t lastPoll, uint32_t remaining);
#else
static inline bool hostRecoverArmed (void) { return false; }
static inline bool hostRecoverOwn (void) { return false; }
static inline uint32_t hostRecoverGateEnter (const UfsSlot &) { return 0; }
static inline void hostRecoverGateLeave (void) {}
static inline bool hostRecoverFault (const UfsSlot &, const char *) { return false; }
static inline UfsRecoverEnd hostRecoverJoin (const UfsSlot &, uint32_t, bool, uint64_t *) { return UfsRecoverEnd::Fail; }
static inline uint32_t hostLinkEvents (const UfsSlot &, uint32_t) { return 0; }
static inline bool hostRecoverCold (void) { return false; }
static inline void hostRecoverCompleted (const UfsSlot &, uint32_t, bool, uint64_t, uint64_t, uint32_t) {}
#endif
// Terminal admission is independent of the reversible suspend hold.
static bool gShutdownStarted;
static bool hostShuttingDown ()
{
  return __atomic_load_n (&gShutdownStarted, __ATOMIC_ACQUIRE);
}

// A recovery decides whether to quarantine at its end.
static void hostQuarantine (void)
{
  if (hostRecoverOwn ()) return;
  gHost.poisoned = true;
  gHost.ready = false;
}

// Completion waits (hostWaitCompletion, supplied by the port): between two polls of a command, a port with the controller's interrupt
// sleeps until the interrupt sees this slot complete (or a short timeout) instead of spinning. `seen` is the slot's completion count
// read before the doorbell was polled, so a completion between that poll and the sleep is not missed.
// UniXNU-piano: hostIrqIssue (bit) (the port's; before each doorbell): true when the entry is to carry the I bit; it forgets the
// entry's last announce. hostInterruptMode (): the handler acknowledges UTRCS (else hostIssue does, as always).
// UniXNU-piano 2026-11-29 (ufs-slots): `bytes` (the command's data size: the adaptive spin of native-ufs-irq-spin=auto treats small
// commands differently), `last` (the clock of the last poll that found the command still running: the wait's length without a
// clock read of its own) and `slept` (the part of the wait spent asleep on the completion interrupt), for gWaitStats.
struct HardwareTransferPort {
  const UfsSlot &slot;
  uint64_t deadline;
  uint32_t seen = 0;
  uint64_t started = mach_absolute_time ();   // when the wait began: the port polls first and sleeps only past its spin budget
  uint32_t bytes = 0;
  uint64_t last = 0, slept = 0;
  uint32_t doorbell () { seen = hostCompletionCount (slot.index); return (read32 (gHost.hc, 0x58) & slot.bit) ? 1U : 0U; }
  // ufs-ahit: with recovery armed, the auto-hibernate / UIC error rule and a recovery's requeue as synthetic bits (RootRecover.h).
  uint32_t interrupt () { const uint32_t is = read32 (gHost.hc, 0x20); return hostRecoverArmed () ? is | hostLinkEvents (slot, is) : is; }
  uint32_t completedOcs () {
    if (!gListUncached) cacheInvalidate (reinterpret_cast<const uint8_t *> (reinterpret_cast<uintptr_t> (slot.utrd) & ~uintptr_t (63)), 64);
    return *reinterpret_cast<volatile uint32_t *> (slot.utrd + 8) & 0xff;
  }
  bool expired () { last = mach_absolute_time (); return last >= deadline; }
  // A sleep moves `last` on by its length: after the last poll's expired() only this delay and the final poll remain.
  void delay () { const uint64_t before = slept; hostWaitCompletion (slot.index, seen, started, bytes, &slept); last += slept - before; }
};

// UniXNU-piano 2026-11-29 (ufs-slots): where the time of the completion waits went, for machdep.native_ufs_slots_stats. A wait is
// polled (the 2 us IODelay between two polls: XNU turns it into a 2 us timed block when the CPU has no idle latency, which ArmCpu
// does not report, so it costs a core in scheduler round trips rather than in a pure spin) or slept (native-ufs-irq=1, past the spin
// budget: the thread is off the CPU until the handler announces its entry). Relaxed counters, no lock.
struct UfsWaitStats {
  uint64_t commands;              // completion waits
  uint64_t spinTicks, sleepTicks; // their polled and slept time
  uint64_t retries, retryUs;      // BUSY / TASK SET FULL answers sent again, and the pauses before them (a timed block in a thread)
};
static UfsWaitStats gWaitStats = {};
static inline void hostWaitAccount (uint64_t waited, uint64_t slept)
{
  if (slept > waited) slept = waited;
  __atomic_fetch_add (&gWaitStats.commands, 1, __ATOMIC_RELAXED);
  __atomic_fetch_add (&gWaitStats.spinTicks, waited - slept, __ATOMIC_RELAXED);
  __atomic_fetch_add (&gWaitStats.sleepTicks, slept, __ATOMIC_RELAXED);
}

static void putBe32 (uint8_t *at, uint32_t value)
{
  at[0] = static_cast<uint8_t> (value >> 24);
  at[1] = static_cast<uint8_t> (value >> 16);
  at[2] = static_cast<uint8_t> (value >> 8);
  at[3] = static_cast<uint8_t> (value);
}

static uint32_t loadBe32 (const uint8_t *at)
{
  return (uint32_t (at[0]) << 24) | (uint32_t (at[1]) << 16) | (uint32_t (at[2]) << 8) | at[3];
}

// Issue the UPIU already placed in the slot's command descriptor through its request list entry. `direction` is
// the UTRD data direction (0 none, 1 from host, 2 to host). Direction 1 is reachable only through hostWrite4k, which
// confines it to the persistent store window. Returns the overall command status
// (0 = completed) in *ocs. Timeout/fatal status quarantines the allocation. Commands of different slots run concurrently:
// each touches only its own entry, descriptor and data area, and rings only its own doorbell bit (writing 0 bits has no effect).
// hostSubmit's halves: hostIssue rings the doorbell (*deadline: when the command times out); hostAwait polls for its completion.
// One caller may have commands of several slots outstanding between them.
// Zero copy (Linux ufshcd and Apple's storage drivers DMA straight into the request's pages): a physical region description table
// built from the caller's buffer (hostBuildPrds) instead of the slot's data area. Up to kMaxPrds entries of up to 256 KiB each, at most
// kXferMax per command; the caller's buffer gets the cache maintenance the data area otherwise gets.
struct UfsPrd { uint64_t addr; uint32_t bytes; };
static constexpr unsigned kMaxPrds = (kUcdStride - kPrdtOffset) / 16;
static constexpr uint32_t kXferMax = 1U << 20, kPrdMax = 256U << 10;
static UfsAtomicField<bool> gZeroCopy = true;

// The doorbell of a prepared command (hostIssue, and hostReissue's requeue), inside the recovery gate.
static void hostRing (const UfsSlot &slot, bool announced, uint32_t timeoutUs, uint64_t *deadline, uint32_t epoch)
{
  if (!hostInterruptMode ()) hostWrite (0x20, 1);  // Acknowledge completion only; preserve error evidence. With interrupts the handler does.
  clock_interval_to_deadline (timeoutUs, kMicrosecondScale, deadline);
  gSlotEpoch[slot.index] = epoch;
  gSlotTimeoutUs[slot.index] = timeoutUs;
  if (hostRecoverCold ()) __atomic_or_fetch (&gSlotCold, slot.bit, __ATOMIC_RELAXED);
  else if (__atomic_load_n (&gSlotCold, __ATOMIC_RELAXED) & slot.bit) __atomic_and_fetch (&gSlotCold, ~slot.bit, __ATOMIC_RELAXED);
  if (announced) {
    // The doorbell first: the handler reads gOutstanding before the doorbell register, so it never takes a bit not yet rung for a
    // finished command (CompletionIrq.h). The waiter polls its own bit after this in any case.
    hostWrite (0x58, slot.bit);
    __atomic_or_fetch (&gOutstanding, slot.bit, __ATOMIC_RELEASE);
  } else {
    __atomic_or_fetch (&gOutstanding, slot.bit, __ATOMIC_RELEASE);
    hostWrite (0x58, slot.bit);
  }
}

// UniXNU-piano: dataSynced (native-ufs-direct's reads, hostReadPrd only): the PRDT names physical pages the caller cleans before and
// invalidates after the command itself (they have no single kernel address), so the data's cache maintenance here is skipped.
static IOReturn hostIssue (const UfsSlot &slot, uint32_t direction, uint32_t dataBytes, uint32_t timeoutUs, uint64_t *deadline,
                           uint32_t *ocs, const UfsPrd *prd = nullptr, unsigned prds = 0, const void *buffer = nullptr,
                           bool dataSynced = false)
{
  *ocs = 15;
  // UniXNU-piano 2026-11-29 (ufs-qos): dataSynced also for writes (data-store-zero-copy: the caller cleaned the client's pages).
  if (prds > kMaxPrds || (prds && !buffer && !dataSynced) || (dataSynced && (!prds || buffer || !direction)))
    return kIOReturnBadArgument;
  if (!timeoutUs || dataBytes > (prds ? kXferMax : kDataMax) || (dataBytes & 3) ||
      (dataBytes ? (direction != 1 && direction != 2) : direction != 0)) return kIOReturnBadArgument;
  if (!slot.bit || (gHost.poisoned && !hostRecoverOwn ())) return kIOReturnNotReady;
  // ufs-ahit: with recovery armed a fault found here (this slot's doorbell still set, a fatal status) is recovered first and checked
  // again (twice at most); unrecovered, or without recovery, the transport is quarantined as before.
  for (unsigned tries = 0;; ++tries) {
    const bool busy = read32 (gHost.hc, 0x58) & slot.bit;
    const bool fatal = !busy && (read32 (gHost.hc, 0x20) & kUfsFatalStatus);
    if (!busy && !fatal) break;
    if (tries < 2 && !hostRecoverOwn () && hostRecoverFault (slot, busy ? "doorbell set before a command" : "fatal status before a command"))
      continue;
    hostQuarantine ();
    return recordTransport (busy ? kIOReturnBusy : kIOReturnIOError, *ocs);
  }
  gRootDiagnostic.command.increment ();
  gRootDiagnostic.type = slot.ucd[0];
  gRootDiagnostic.lun = slot.ucd[2];
  gRootDiagnostic.opcode = slot.ucd[slot.ucd[0] == 1 ? 16 : 12];
  gRootDiagnostic.scsi = 0xffff;
  gRootDiagnostic.response = 0;
  gRootDiagnostic.protocol = 0;
  gRootDiagnostic.residual = 0;
  gRootDiagnostic.sense = 0;
  uint8_t *utrd = slot.utrd;
  uint64_t ucdPhys = slot.ucdPhys;
  uint32_t *words = reinterpret_cast<uint32_t *> (utrd);
  for (unsigned index = 0; index < 8; index++) {
    words[index] = 0;
  }
  // I (bit 24): the completion sets IS.UTRCS and raises the interrupt (UFSHCI UTRD dword 0; Linux ufshcd UTP_REQ_DESC_INT_CMD).
  // UniXNU-piano: set whenever the port has the line attached (hostIrqIssue; never without native-ufs-irq=1), also while the live
  // switch or a sleep has the mode off (IE masks the line then), so a command in flight when the mode comes back is announced.
  // ufs-iacr: with the aggregation ACTIVE on the controller (gUfsIacrActive, RootQueue.h) a SCSI command's entry (COMMAND
  // UPIU, type 0x01) carries NO I bit: the I bit fires an immediate UTRCS that bypasses UTRIACR's coalescing (UFSHCI; Linux
  // ufshcd marks only the dev commands as intr_cmd), so it would keep the ~1 interrupt per command the aggregation is there to
  // remove. The completion is announced all the same — the handler's batch announces every entry whose doorbell cleared, the
  // announce bookkeeping (hostIrqIssue's forget, gOutstanding, hostRing's ordering) is untouched. Admin commands (NOP OUT,
  // query; type != 0x01) keep the I bit: a bring-up or recovery probe must interrupt at once; with aggregation off or fallen
  // back every entry keeps it, as qualified.
  const bool announced = hostIrqIssue (slot.bit);
  const bool iBit = announced && (!gUfsIacrActive || slot.ucd[0] != 0x01);
  words[0] = 0x10000000U | (direction << 25) | (iBit ? 1U << 24 : 0U);
  words[2] = 0x0fU;
  words[4] = static_cast<uint32_t> (ucdPhys);
  words[5] = static_cast<uint32_t> (ucdPhys >> 32);
  words[6] = (512U >> 2) | ((kRspOffset >> 2) << 16);
  const unsigned entries = dataBytes ? (prds ? prds : 1U) : 0U;
  words[7] = entries | ((kPrdtOffset >> 2) << 16);
  if (dataBytes) {
    uint32_t *table = reinterpret_cast<uint32_t *> (slot.ucd + kPrdtOffset);
    uint64_t sum = 0;
    for (unsigned i = 0; i < entries; ++i) {
      const uint64_t address = prds ? prd[i].addr : slot.dataPhys;
      const uint32_t bytes = prds ? prd[i].bytes : dataBytes;
      if (!bytes || bytes > kPrdMax || (bytes & 3) || (address & 3)) return kIOReturnBadArgument;
      table[4 * i] = static_cast<uint32_t> (address);
      table[4 * i + 1] = static_cast<uint32_t> (address >> 32);
      table[4 * i + 2] = 0;
      table[4 * i + 3] = bytes - 1;
      sum += bytes;
    }
    if (sum != dataBytes) return kIOReturnBadArgument;
  }
  if (!gListUncached) cacheCivac (slot.utrd, 32);
  cacheCivac (slot.ucd, kPrdtOffset + 16 * (entries ? entries : 1U));
  if (dataBytes && !dataSynced) {
    const uint64_t cleanStart = hostPerfNow ();
    cacheCivac (prds ? buffer : slot.data, dataBytes);
    hostPerfSpan (kUfsPerfClean, cleanStart, dataBytes);
  }
  // Preparation can overlap a fault on another slot. Recheck before handing this slot to the controller.
  // ufs-ahit: the doorbell is rung inside the recovery gate (a recovery waits for the rings in progress and holds new ones), and the
  // command records the epoch it was rung in.
  const uint32_t epoch = hostRecoverGateEnter (slot);
  if (gHost.poisoned && !hostRecoverOwn ()) { hostRecoverGateLeave (); return kIOReturnNotReady; }
  hostRing (slot, announced, timeoutUs, deadline, epoch);
  hostRecoverGateLeave ();
  hostPerfDepth (1);
  return kIOReturnSuccess;
}

// A requeue (RootRecover.h, after a link recovery took this slot's doorbell away): its request list entry, command UPIU and PRDT are
// as hostIssue left them, and the data was cleaned for it then (the caller does not touch it while the command is in flight); only the
// status the controller writes (the entry's OCS, the response UPIU) is reset before the same command is rung again with a fresh
// timeout. false: not rung (the transport is quarantined, or the slot is still the controller's).
static bool hostReissue (const UfsSlot &slot, uint64_t *deadline)
{
  const uint32_t epoch = hostRecoverGateEnter (slot);
  if (gHost.poisoned || (read32 (gHost.hc, 0x58) & slot.bit) || (read32 (gHost.hc, 0x20) & kUfsFatalStatus)) {
    hostRecoverGateLeave ();
    return false;
  }
  reinterpret_cast<volatile uint32_t *> (slot.utrd)[2] = 0x0fU;
  memset (slot.ucd + kRspOffset, 0, kPrdtOffset - kRspOffset);
  if (!gListUncached) cacheCivac (slot.utrd, 32);
  cacheCivac (slot.ucd + kRspOffset, kPrdtOffset - kRspOffset);
  const bool announced = hostIrqIssue (slot.bit);
  hostRing (slot, announced, gSlotTimeoutUs[slot.index], deadline, epoch);
  hostRecoverGateLeave ();
  return true;
}

// *live (when given): set when this command was rung and did not complete (a timeout or a transfer error): the controller may still
// own its data pages. The only such case; a refusal before the doorbell or a completed command with a bad response leaves it false.
static IOReturn hostAwait (const UfsSlot &slot, unsigned direction, uint32_t dataBytes, uint64_t deadline, uint32_t *ocs,
                           const void *buffer = nullptr, bool dataSynced = false, bool *live = nullptr)
{
  // UniXNU-piano 2026-11-29 (ufs-qos): hostWaitBegin / hostWaitEnd (the port's): the CPU latency hold while somebody waits
  // (CpuQos.h) and auto spin's service time (CompletionIrq.h ufsIrqObserve).
  hostWaitBegin ();
  // ufs-ahit: a command rung after the link idled past the auto-hibernate timer waits for the controller's Hibern8 exit too: it is
  // not spun for (bytes 0 to the wait policy: auto spins only small commands of a known size) and its wait is no service-time sample.
  const bool cold = __atomic_load_n (&gSlotCold, __ATOMIC_RELAXED) & slot.bit;
  UfsTransferPoll state;
  const uint64_t deviceStart = hostPerfNow ();
  UfsTransferEnd end;
  uint64_t waited = 0, slept = 0, lastPoll = 0;
  unsigned round = 0;
  for (;; ++round) {
    HardwareTransferPort port = { slot, deadline, 0 };
    port.bytes = cold || round ? 0 : dataBytes;
    port.last = port.started;
    state = UfsTransferPoll {};
    end = pollUfsTransfer (port, state);
    waited += port.last - port.started;
    slept += port.slept;
    lastPoll = port.last;
    // ufs-ahit: with recovery armed a failed wait joins (or starts) the link recovery, which rings the command again (Requeue) or
    // finds it still the controller's (Repoll); a recovery's own commands and the kUfsRequeueMax-th failure end here as before.
    if (end == UfsTransferEnd::Completed || round >= kUfsRequeueMax || !hostRecoverArmed () || hostRecoverOwn ()) break;
    if (hostRecoverJoin (slot, state.interruptSeen, end == UfsTransferEnd::Timeout, &deadline) == UfsRecoverEnd::Fail) break;
  }
  hostWaitAccount (waited, slept);
  hostWaitEnd (cold || round ? 0 : dataBytes, waited, slept);
  hostPerfDepth (-1);
  hostPerfSpan (kUfsPerfDevice, deviceStart, dataBytes);
  if (end == UfsTransferEnd::Completed)
    hostRecoverCompleted (slot, dataBytes, cold, waited, lastPoll, __atomic_and_fetch (&gOutstanding, ~slot.bit, __ATOMIC_RELEASE));
  gRootDiagnostic.polls = state.polls;
  gRootDiagnostic.dbSeen = state.doorbellSeen;
  gRootDiagnostic.isSeen = state.interruptSeen;
  *ocs = state.ocs;
  if (end != UfsTransferEnd::Completed) {
    // No cancel/reset/retry (or, ufs-ahit, the recovery could not bring the link back): the controller may still own the buffer, even
    // with DB=0. Keep it allocated and prohibit all subsequent CPU writes.
    if (live) *live = true;
    hostQuarantine ();
    return recordTransport (end == UfsTransferEnd::Timeout ? kIOReturnTimeout : kIOReturnIOError, *ocs);
  }
  cacheInvalidate (slot.ucd, kPrdtOffset);
  // Only data-in commands let the controller modify payload memory. A WRITE's
  // source was cleaned before submission and the response lives in the UCD.
  if (direction == 2 && dataBytes && !dataSynced) {
    const uint64_t invalidateStart = hostPerfNow ();
    cacheInvalidate (buffer ? buffer : slot.data, dataBytes);
    hostPerfSpan (kUfsPerfInval, invalidateStart, dataBytes);
  }
  gRootDiagnostic.response = loadBe32 (slot.ucd + kRspOffset);
  return recordTransport (*ocs == 0 ? kIOReturnSuccess : kIOReturnIOError, *ocs);
}

static IOReturn hostSubmit (const UfsSlot &slot, uint32_t direction, uint32_t dataBytes, uint32_t timeoutUs, uint32_t *ocs)
{
  uint64_t deadline = 0;
  IOReturn result = hostIssue (slot, direction, dataBytes, timeoutUs, &deadline, ocs);
  return result != kIOReturnSuccess ? result : hostAwait (slot, direction, dataBytes, deadline, ocs);
}

static bool hostClearUcd (const UfsSlot &slot)
{
  if (!slot.bit || (gHost.poisoned && !hostRecoverOwn ())) return false;
  // Check before touching the command/response area, not just before ringing. ufs-ahit: recovered first when armed (hostIssue).
  for (unsigned tries = 0;; ++tries) {
    const bool busy = read32 (gHost.hc, 0x58) & slot.bit;
    const bool fatal = !busy && (read32 (gHost.hc, 0x20) & kUfsFatalStatus);
    if (!busy && !fatal) break;
    if (tries < 2 && !hostRecoverOwn () && hostRecoverFault (slot, busy ? "doorbell set before a command" : "fatal status before a command"))
      continue;
    hostQuarantine ();
    recordTransport (busy ? kIOReturnBusy : kIOReturnIOError, 15);
    return false;
  }
  uint32_t *words = reinterpret_cast<uint32_t *> (slot.ucd);
  for (unsigned index = 0; index < (kPrdtOffset + 16) / 4; index++) {
    words[index] = 0;
  }
  return true;
}

static IOReturn hostProtocolError (uint32_t reason)
{
  gRootDiagnostic.protocol = reason;
  hostQuarantine ();
  // Response validation runs only after a successful transfer (OCS zero).
  return recordTransport (kIOReturnIOError, 0);
}

// Validate a completed response before interpreting zero-filled status bytes.
// Protocol codes: 1 type, 2 task tag, 3 LUN, 4 length/EHS, 5 query echo,
// 6 short/overrun transfer, 7 nonzero NOP result.
static IOReturn hostResponseHeader (const UfsSlot &slot, uint8_t type, uint8_t lun, uint8_t tag)
{
  const uint8_t *rsp = slot.ucd + kRspOffset;
  if (rsp[0] != type) return hostProtocolError (1);
  if (rsp[3] != tag) return hostProtocolError (2);
  if (rsp[2] != lun) return hostProtocolError (3);
  unsigned length = (unsigned (rsp[10]) << 8) | rsp[11];
  if (rsp[8] || length > 512 - 32) return hostProtocolError (4);
  return kIOReturnSuccess;
}

// Bring-up commands (NOP, query, the wake-up SCSI commands) run on slot 0 before any other command can start.
// ufs-ahit: hostNopOn and hostQueryOn also serve a link recovery on its own slot (RootRecover.h).
static IOReturn hostNopOn (const UfsSlot &slot, uint32_t timeoutUs = 200000)
{
  if (!hostClearUcd (slot)) return kIOReturnNotReady;
  slot.ucd[3] = 1;
  uint32_t ocs = 15;
  IOReturn result = hostSubmit (slot, 0, 0, timeoutUs, &ocs);
  if (result != kIOReturnSuccess) return result;
  result = hostResponseHeader (slot, 0x20, 0, 1);
  if (result != kIOReturnSuccess) return result;
  const uint8_t *rsp = slot.ucd + kRspOffset;
  if (rsp[10] || rsp[11]) return hostProtocolError (4);
  if (rsp[6] || rsp[7]) return hostProtocolError (7);
  return kIOReturnSuccess;
}

static IOReturn hostNop (void) { return hostNopOn (ufsSlot (0)); }

// Run a SCSI command. direction 0: no data, 1: host -> device from the DMA data area (already filled by the caller), 2: device
// -> host into the DMA data area. Callers other than hostWrite4k never pass direction 1.
// The task tag is the slot's request list entry, unique among the commands in flight. hostScsiIssue builds and rings the command,
// hostScsiAwait waits for it and checks its response; hostScsiDir runs both.
static IOReturn hostScsiIssue (const UfsSlot &slot, uint8_t lun, const uint8_t *cdb, unsigned cdbLength, unsigned direction,
                               uint32_t dataBytes, uint32_t timeoutUs, uint64_t *deadline, uint32_t *scsiStatus,
                               const UfsPrd *prd = nullptr, unsigned prds = 0, const void *buffer = nullptr, bool dataSynced = false)
{
  *scsiStatus = 0xffff;
  if (!cdb || !cdbLength || cdbLength > 16 || dataBytes > (prds ? kXferMax : kDataMax) || direction > 2 ||
      (dataBytes & 3) || (dataBytes ? !direction : direction)) return kIOReturnBadArgument;
  if (!hostClearUcd (slot)) return kIOReturnNotReady;
  uint8_t *ucd = slot.ucd;
  const uint8_t tag = static_cast<uint8_t> (slot.entry);
  ucd[0] = 0x01;                      // COMMAND UPIU
  ucd[1] = direction == 2 ? 0x40 : direction == 1 ? 0x20 : 0x00;   // R: data in, W: data out
  ucd[2] = lun;
  ucd[3] = tag;
  putBe32 (ucd + 12, dataBytes);
  for (unsigned index = 0; index < cdbLength; index++) {
    ucd[16 + index] = cdb[index];
  }
  uint32_t ocs = 0xf;
  return hostIssue (slot, direction ? direction : 0U, dataBytes, timeoutUs, deadline, &ocs, prd, prds, buffer, dataSynced);
}

static IOReturn hostScsiAwait (const UfsSlot &slot, uint8_t lun, unsigned direction, uint32_t dataBytes, uint64_t deadline,
                               uint32_t *scsiStatus, const void *buffer = nullptr, bool dataSynced = false, bool *live = nullptr)
{
  *scsiStatus = 0xffff;
  uint32_t ocs = 0xf;
  IOReturn status = hostAwait (slot, direction, dataBytes, deadline, &ocs, buffer, dataSynced, live);
  if (status != kIOReturnSuccess) return status;
  const uint8_t tag = static_cast<uint8_t> (slot.entry);
  status = hostResponseHeader (slot, 0x21, lun, tag);
  if (status != kIOReturnSuccess) return status;
  const uint8_t *rsp = slot.ucd + kRspOffset;
  *scsiStatus = (uint32_t (rsp[6]) << 8) | rsp[7];
  gRootDiagnostic.scsi = *scsiStatus;
  // ufs-ahit: the logical units that answered (a host reset's device init clears their unit attention: RootRecover.h).
  if (lun < 8 && !(__atomic_load_n (&gLunsAnswered, __ATOMIC_RELAXED) & (1U << lun)))
    __atomic_or_fetch (&gLunsAnswered, 1U << lun, __ATOMIC_RELAXED);
  const uint32_t residual = loadBe32 (rsp + 12);
  gRootDiagnostic.residual = residual;
  unsigned length = (unsigned (rsp[10]) << 8) | rsp[11];
  if (length) {
    unsigned senseLength = (unsigned (rsp[32]) << 8) | rsp[33];
    if (length < 2 || senseLength > length - 2) return hostProtocolError (4);
    const uint8_t *sense = rsp + 34;
    if (senseLength >= 14 && ((sense[0] & 0x7f) == 0x70 || (sense[0] & 0x7f) == 0x71))
      gRootDiagnostic.sense = (uint32_t (sense[2] & 15) << 16) | (uint32_t (sense[12]) << 8) | sense[13];
    else if (senseLength >= 4 && ((sense[0] & 0x7f) == 0x72 || (sense[0] & 0x7f) == 0x73))
      gRootDiagnostic.sense = (uint32_t (sense[1] & 15) << 16) | (uint32_t (sense[2]) << 8) | sense[3];
  }
  if (!*scsiStatus && ((rsp[1] & 0x60) || residual)) return hostProtocolError (6);
  IOReturn result = *scsiStatus == 0 ? kIOReturnSuccess : kIOReturnNotReady;
  gRootDiagnostic.result = static_cast<uint32_t> (result);
  return result;
}

static IOReturn hostScsiDir (const UfsSlot &slot, uint8_t lun, const uint8_t *cdb, unsigned cdbLength, unsigned direction,
                             uint32_t dataBytes, uint32_t timeoutUs, uint32_t *scsiStatus,
                             const UfsPrd *prd = nullptr, unsigned prds = 0, const void *buffer = nullptr, bool dataSynced = false,
                             bool *live = nullptr)
{
  uint64_t deadline = 0;
  IOReturn status = hostScsiIssue (slot, lun, cdb, cdbLength, direction, dataBytes, timeoutUs, &deadline, scsiStatus, prd, prds, buffer,
                                   dataSynced);
  return status != kIOReturnSuccess ? status : hostScsiAwait (slot, lun, direction, dataBytes, deadline, scsiStatus,
                                                              prds ? buffer : nullptr, dataSynced, live);
}

// The original read-only entry point: data, when present, always flows device -> host.
static IOReturn hostScsi (uint8_t lun, const uint8_t *cdb, unsigned cdbLength, bool toHost, uint32_t dataBytes,
                          uint32_t timeoutUs, uint32_t *scsiStatus)
{
  if (dataBytes && !toHost) { *scsiStatus = 0xffff; return kIOReturnBadArgument; }
  return hostScsiDir (ufsSlot (0), lun, cdb, cdbLength, dataBytes ? 2U : 0U, dataBytes, timeoutUs, scsiStatus);
}

// Query request on slot 0 (bring-up only, nothing else in flight). Opcodes 0x03 READ ATTRIBUTE / 0x05 READ FLAG as a standard
// read request (function 0x01); UniXNU-piano 2026-11-25: 0x06 SET FLAG / 0x07 CLEAR FLAG as a standard write request (function
// 0x81, as Linux ufshcd_query_flag) and the index field (RootDevice.h). Returns the value field (a flag: its value byte). A
// response code other than 0 (an IDN the device does not have, a flag it refuses) is kIOReturnError and leaves the transport as
// it was; a malformed response quarantines it as every other command does.
static IOReturn hostQueryOn (const UfsSlot &slot, uint8_t opcode, uint8_t idn, uint8_t index, uint32_t *value)
{
  const bool write = opcode == 6 || opcode == 7;
  if (!value || (opcode != 3 && opcode != 5 && !write)) return kIOReturnBadArgument;
  if (!hostClearUcd (slot)) return kIOReturnNotReady;
  uint8_t *ucd = slot.ucd;
  ucd[0] = 0x16;                      // QUERY REQUEST
  ucd[3] = 1;
  ucd[5] = write ? 0x81 : 0x01;       // standard write / read request (header dword 1, byte 1)
  ucd[12] = opcode;
  ucd[13] = idn;
  ucd[14] = index;
  uint32_t ocs = 0xf;
  IOReturn status = hostSubmit (slot, 0, 0, 200000, &ocs);
  if (status != kIOReturnSuccess) {
    return status;
  }
  status = hostResponseHeader (slot, 0x36, 0, 1);
  if (status != kIOReturnSuccess) return status;
  const uint8_t *rsp = ucd + kRspOffset;
  if (rsp[10] || rsp[11]) return hostProtocolError (4);
  if (rsp[12] != opcode || rsp[13] != idn || rsp[14] != index || rsp[15]) return hostProtocolError (5);
  if (rsp[6] != 0) {
    gRootDiagnostic.result = static_cast<uint32_t> (kIOReturnError);
    return kIOReturnError;
  }
  *value = loadBe32 (rsp + 20);
  return kIOReturnSuccess;
}
static IOReturn hostQuery (uint8_t opcode, uint8_t idn, uint8_t index, uint32_t *value)
{
  return hostQueryOn (ufsSlot (0), opcode, idn, index, value);
}

// READ DESCRIPTOR (query opcode 0x01, a standard read request): LENGTH 255 in the request, the descriptor in
// the response's data segment after its 32-byte header. Up to `max` bytes go to `out`, their count to *length. The framing is checked
// as for every query (a malformed header quarantines the transport); an answer that is well framed but not the descriptor asked for
// (an echo or a descriptor header that does not match, an empty data segment) is kIOReturnError and leaves the transport as it was:
// this read is informational. The runtime caller additionally requires an untruncated descriptor and a zero selector echo.
static IOReturn hostQueryDescriptorOn (const UfsSlot &slot, uint8_t tag, uint8_t idn, uint8_t index,
                                       uint8_t *out, unsigned max, unsigned *length, bool strict)
{
  if (!hostClearUcd (slot)) return kIOReturnNotReady;
  uint8_t *ucd = slot.ucd;
  ucd[0] = 0x16;                      // QUERY REQUEST
  ucd[3] = tag;
  ucd[5] = 0x01;                      // standard read request
  ucd[12] = 0x01;                     // READ DESCRIPTOR
  ucd[13] = idn;
  ucd[14] = index;
  ucd[19] = 0xff;                     // LENGTH 255 (QUERY_DESC_MAX_SIZE)
  uint32_t ocs = 0xf;
  IOReturn status = hostSubmit (slot, 0, 0, 200000, &ocs);
  if (status != kIOReturnSuccess) return status;
  status = hostResponseHeader (slot, 0x36, 0, tag);
  if (status != kIOReturnSuccess) return status;
  const uint8_t *rsp = ucd + kRspOffset;
  if (rsp[6] != 0) return kIOReturnError;                                  // the device refused (an IDN or index it lacks)
  if (rsp[12] != 0x01 || rsp[13] != idn || rsp[14] != index) return kIOReturnError;
  const unsigned segment = (unsigned (rsp[10]) << 8) | rsp[11];             // hostResponseHeader: at most 480
  if (segment < 2 || rsp[32 + 1] != idn) return kIOReturnError;
  if (strict && (rsp[15] || rsp[32] < 2 || rsp[32] > segment)) return kIOReturnError;
  unsigned n = rsp[32] < segment ? rsp[32] : segment;                      // bLength
  if (n > max) n = max;
  memcpy (out, rsp + 32, n);
  *length = n;
  return kIOReturnSuccess;
}

// The queue-depth probe still uses slot 0 and tag 1 during single-threaded bring-up.
static IOReturn hostQueryDescriptor (uint8_t idn, uint8_t index, uint8_t *out, unsigned max, unsigned *length)
{
  *length = 0;
  if (!out || !max) return kIOReturnBadArgument;
  return hostQueryDescriptorOn (ufsSlot (0), 1, idn, index, out, max, length, false);
}

// The original read-only entry point (index 0).
static IOReturn hostQueryRead (uint8_t opcode, uint8_t idn, uint32_t *value)
{
  if (opcode != 3 && opcode != 5) return kIOReturnBadArgument;
  return hostQuery (opcode, idn, 0, value);
}

// ---- Command slots ------------------------------------------------------------------------------------------------
// gSlotCount slots exist (hostSlotsInit: what the DMA region and the request list hold). With more than one, the last is kept for
// the panic path, which must not wait, and the others form the pool that block I/O takes a slot from for one command.
static unsigned gSlotCount = 1;
static uint32_t gSlotFree = 1;
static IOLock *gSlotLock = nullptr;
// Pool statistics (under gSlotLock): slots taken now, the most taken at once, takes that had to wait for a slot.
static uint32_t gSlotsBusy = 0, gSlotsPeak = 0;
static uint64_t gSlotWaits = 0;
// UniXNU-piano 2026-11-29 (ufs-slots): the pool's limit and reserve (under gSlotLock).
//   gSlotPool     the pooled slots: all but the panic's (31 of 32 with the request list on its own page, RootTransportLayout.h)
//   gSlotEnabled  the pooled slots the limit lets in (the lowest gSlotLimit of gSlotPool). A slot outside it that comes back is
//                 retired instead of freed; one let in again is handed to the oldest waiter or freed (hostSlotLimitSet)
//   gSlotTaken    the pooled slots held now (a slot handed to a waiter included)
//   gSlotReserve  free slots an opportunistic take leaves for the others: an extra command of a request that already has one in
//                 flight (hostStoreBegin with `spare`: data-store-split's lanes) is not started while at most this many are free,
//                 so a large request's lanes never take the last slots from a 4 KiB read. Ordinary takes ignore it.
// Default: the limit is the whole pool, the reserve 0 (NativeUfs.cpp sets native-ufs-slot-reserve's value at the bring-up).
static uint32_t gSlotPool = 1, gSlotEnabled = 1, gSlotTaken = 0;
static unsigned gSlotLimit = 1, gSlotReserve = 0;
// What the takers saw (under gSlotLock): takes, their time asleep for a slot, opportunistic takes refused for the reserve, and the
// slots held right after each take (this one included) in the buckets 1, 2, 3-4, 5-8, 9-12, 13-16, 17-20, 21-24, 25-28, 29-31.
struct UfsSlotTakeStats {
  uint64_t takes, waitTicks, spareRefused;
  uint64_t inflight[10];
};
static UfsSlotTakeStats gSlotTakeStats = {};
static constexpr unsigned kUfsInflightBuckets = 10;
static unsigned ufsInflightBucket (uint32_t held)
{
  if (held <= 2) return held ? held - 1 : 0;
  if (held <= 4) return 2;
  if (held <= 8) return 3;
  const unsigned bucket = 4 + (held - 9) / 4;
  return bucket < kUfsInflightBuckets ? bucket : kUfsInflightBuckets - 1;
}
// With the pool empty, takers queue in arrival order. On a one-slot host an eligible
// queued Data read may pass the head at a command boundary, at most once per head.
struct UfsSlotWaiter { UfsSlotWaiter *next; int slot; bool preferred, bypassed; };
static UfsSlotWaiter *gSlotWaitHead = nullptr, *gSlotWaitTail = nullptr;
static unsigned gSlotPreferred = 0;
// Set once by the panic path (native_ufs_log_panic). With one slot the panic writer tries to obtain it for 200 ms.
// Commands only poll (TransferPoll.h), so they also run with interrupts masked.
static UfsAtomicField<bool> gHostPanic;
static bool gPanicSlotBusy, gPanicSingleReserved;
// UniXNU-piano: the queue hold of a system sleep (RootPower.h, native-ufs-suspend=1; under gSlotLock). While it is set no command
// takes a slot: a taker waits (counted in gHoldWaits) until the link is back and the hold released, so nothing reaches the
// controller with the link in Hibern8. The panic path does not wait. Never set without native-ufs-suspend=1.
static bool gHostHeld = false;
static uint64_t gHoldWaits = 0;

static void hostSlotsInit (unsigned count, IOLock *lock)
{
  gSlotCount = count < 1 ? 1 : count > kSlots ? kSlots : count;
  gSlotFree = gSlotCount > 1 ? (1U << (gSlotCount - 1)) - 1 : 1;
  gSlotPool = gSlotEnabled = gSlotFree;
  gSlotTaken = 0;
  gSlotLimit = static_cast<unsigned> (__builtin_popcount (gSlotPool));
  gSlotLock = lock;
}

// Under gSlotLock: `index` is now held by its taker.
static void hostSlotTaken (unsigned index)
{
  gSlotTaken |= 1U << index;
  ++gSlotTakeStats.takes;
  ++gSlotTakeStats.inflight[ufsInflightBucket (gSlotsBusy + 1)];
  if (++gSlotsBusy > gSlotsPeak) gSlotsPeak = gSlotsBusy;
}

// Under gSlotLock: unlink the waiter that gets the next slot (the head, or on a one-slot host a preferred read once per head).
static UfsSlotWaiter *hostSlotNextWaiter ()
{
  UfsSlotWaiter *waiter = gSlotWaitHead;
  if (!waiter) return nullptr;
  UfsSlotWaiter *previous = nullptr;
  if (gSlotPreferred && !waiter->preferred && !waiter->bypassed) {
    for (auto *it = waiter; it->next; it = it->next) {
      if (!it->next->preferred) continue;
      waiter->bypassed = true;
      previous = it;
      waiter = it->next;
      break;
    }
  }
  if (previous) previous->next = waiter->next; else gSlotWaitHead = waiter->next;
  if (gSlotWaitTail == waiter) gSlotWaitTail = previous;
  if (waiter->preferred) --gSlotPreferred;
  return waiter;
}

// Returns the slot to use; *pooled says whether it must be given back.
static UfsSlot hostSlotTake (bool *pooled, bool preferRead = false)
{
  *pooled = false;
  if (hostShuttingDown ()) return {};
  if (gHostPanic) {
    if (__atomic_exchange_n (&gPanicSlotBusy, true, __ATOMIC_ACQUIRE)) return {};
    if (gSlotCount > 1) return ufsSlot (gSlotCount - 1);
    if (gPanicSingleReserved) return ufsSlot (0);
    for (unsigned tries = 0; tries < 200000; tries++) {
      if (IOLockTryLock (gSlotLock)) {
        const bool free = gSlotFree & 1;
        if (free) gSlotFree = 0;
        IOLockUnlock (gSlotLock);
        if (free) { gPanicSingleReserved = true; return ufsSlot (0); }
      }
      IODelay (1);
    }
    // A cleared doorbell still leaves the previous CPU owning this slot and its response.
    __atomic_store_n (&gPanicSlotBusy, false, __ATOMIC_RELEASE);
    return {};
  }
  IOLockLock (gSlotLock);
  while (gHostHeld && !hostShuttingDown ()) {
    ++gHoldWaits;
    IOLockSleep (gSlotLock, &gHostHeld, THREAD_UNINT);
  }
  if (hostShuttingDown ()) { IOLockUnlock (gSlotLock); return {}; }
  unsigned index;
  if (gSlotFree) {
    index = static_cast<unsigned> (__builtin_ctz (gSlotFree));
    gSlotFree &= ~(1U << index);
  } else {
    // No free slot: the taker sleeps (never spins) until a giver hands it one, in arrival order.
    ++gSlotWaits;
    const uint64_t waitStart = mach_absolute_time ();
    UfsSlotWaiter waiter = { nullptr, -1, preferRead && gSlotCount == 1, false };
    if (waiter.preferred) ++gSlotPreferred;
    if (gSlotWaitTail) gSlotWaitTail->next = &waiter; else gSlotWaitHead = &waiter;
    gSlotWaitTail = &waiter;
    while (waiter.slot == -1) IOLockSleep (gSlotLock, &waiter, THREAD_UNINT);
    if (waiter.slot < 0) { IOLockUnlock (gSlotLock); return {}; }
    index = static_cast<unsigned> (waiter.slot);
    gSlotTakeStats.waitTicks += mach_absolute_time () - waitStart;
  }
  hostSlotTaken (index);
  IOLockUnlock (gSlotLock);
  *pooled = true;
  return ufsSlot (index);
}

static void hostSlotGive (const UfsSlot &slot, bool pooled)
{
  if (!pooled) {
    if (slot.bit) __atomic_store_n (&gPanicSlotBusy, false, __ATOMIC_RELEASE);
    return;
  }
  if (gHostPanic) return;   // CPUs may be stopped while holding the pool lock.
  IOLockLock (gSlotLock);
  --gSlotsBusy;
  const uint32_t bit = 1U << slot.index;
  if (!(gSlotEnabled & bit)) {
    gSlotTaken &= ~bit;                       // retired: the limit was lowered while this slot was held
  } else if (UfsSlotWaiter *waiter = hostSlotNextWaiter ()) {
    waiter->slot = static_cast<int> (slot.index);
    IOLockWakeup (gSlotLock, waiter, true);
  } else {
    gSlotFree |= bit;
    gSlotTaken &= ~bit;
  }
  IOLockUnlock (gSlotLock);
}

// UniXNU-piano 2026-11-29 (ufs-slots): how many pooled slots may be held at once (1 .. the pool; native-ufs-qd=1 caps it at the
// device's queue depth less one, machdep.native_ufs_slots_limit sets it live). Lowering it takes the free slots above the new limit
// out of the pool and retires the held ones when they come back (a command in flight is never touched); raising it hands the slots
// let in to the oldest waiters, else frees them. Returns the limit set.
static unsigned hostSlotLimitSet (unsigned limit)
{
  IOLockLock (gSlotLock);
  const unsigned pooled = static_cast<unsigned> (__builtin_popcount (gSlotPool));
  if (limit < 1) limit = 1;
  if (limit > pooled) limit = pooled;
  uint32_t enabled = 0;
  unsigned n = 0;
  for (uint32_t bits = gSlotPool; bits && n < limit; bits &= bits - 1, ++n) enabled |= bits & (~bits + 1);
  const uint32_t admitted = enabled & ~gSlotEnabled & ~gSlotTaken;
  gSlotEnabled = enabled;
  gSlotLimit = limit;
  gSlotFree &= enabled;
  for (uint32_t bits = admitted; bits; bits &= bits - 1) {
    const unsigned index = static_cast<unsigned> (__builtin_ctz (bits));
    if (UfsSlotWaiter *waiter = hostSlotNextWaiter ()) {
      gSlotTaken |= 1U << index;
      waiter->slot = static_cast<int> (index);
      IOLockWakeup (gSlotLock, waiter, true);
    } else {
      gSlotFree |= 1U << index;
    }
  }
  IOLockUnlock (gSlotLock);
  return limit;
}

// A command the device refused for now: BUSY (0x08) or TASK SET FULL (0x28), as when more commands are queued than it accepts. It is
// sent again after a short pause, up to kBusyRetries times; any other status is final.
static constexpr unsigned kBusyRetries = 50;
static bool hostRetryable (IOReturn status, uint32_t scsi, unsigned attempt)
{
  if (status != kIOReturnNotReady || hostShuttingDown () || (scsi != 0x08 && scsi != 0x28) || attempt >= kBusyRetries) return false;
  // UniXNU-piano 2026-11-29 (ufs-slots): counted. In a thread the pause is a timed block, not a spin (XNU blocks every delay that
  // ml_delay_should_spin refuses, and with no idle latency registered it refuses all of them); with interrupts off it spins.
  const uint32_t pause = attempt < 4 ? 50U << attempt : 1000U;
  __atomic_fetch_add (&gWaitStats.retries, 1, __ATOMIC_RELAXED);
  __atomic_fetch_add (&gWaitStats.retryUs, pause, __ATOMIC_RELAXED);
  IODelay (pause);
  return true;
}

// The PRDT of a buffer for zero copy: its pages' DMA addresses (hostDmaAddress, supplied by the port; 0 = not reachable), adjacent
// pages merged. 0 when the buffer does not qualify (not page aligned, a partial page, longer than kXferMax, an unreachable page, more
// than kMaxPrds entries): the caller then uses the slot's data area.
static unsigned hostBuildPrds (const void *buffer, uint64_t bytes, UfsPrd *prd)
{
  if (!gZeroCopy || (reinterpret_cast<uintptr_t> (buffer) & 4095) || !bytes || (bytes & 4095) || bytes > kXferMax) return 0;
  unsigned count = 0;
  for (uint64_t at = 0; at < bytes; at += 4096) {
    const uint64_t address = hostDmaAddress (static_cast<const uint8_t *> (buffer) + at);
    if (!address || (address & 4095)) return 0;
    if (count && prd[count - 1].addr + prd[count - 1].bytes == address && prd[count - 1].bytes + 4096 <= kPrdMax) {
      prd[count - 1].bytes += 4096;
    } else {
      if (count == kMaxPrds) return 0;
      prd[count].addr = address; prd[count].bytes = 4096; ++count;
    }
  }
  return count;
}

// Read `blocks` 4096-byte blocks of LUN `lun` starting at `lba` into dst: one command of up to kXferMax straight into dst when it
// qualifies for zero copy, else commands of up to kDataMax through the slot's data area.
static IOReturn hostRead4k (uint8_t lun, uint64_t lba, uint32_t blocks, void *dst, bool *live = nullptr, bool preferRead = false)
{
  if (live) *live = false;
  if (!gHost.ready || !dst || !ufsRangeFitsRead10 (lba, blocks)) {
    return kIOReturnBadArgument;
  }
  UfsPrd prd[kMaxPrds];
  // Only callers that can quarantine their buffer may lend it to the controller.
  const unsigned prds = live && blocks <= kXferMax / 4096 ? hostBuildPrds (dst, uint64_t (blocks) * 4096, prd) : 0;
  if (!prds && blocks > kDataMax / 4096) {
    // Beyond one command: pieces of kXferMax (each tried for zero copy again), or of kDataMax through the data area.
    const uint32_t step = blocks > kXferMax / 4096 ? kXferMax / 4096 : kDataMax / 4096;
    for (uint32_t done = 0; done < blocks;) {
      const uint32_t chunk = blocks - done > step ? step : blocks - done;
      IOReturn status = hostRead4k (lun, lba + done, chunk, static_cast<uint8_t *> (dst) + uint64_t (done) * 4096, live, preferRead);
      if (status != kIOReturnSuccess) return status;
      done += chunk;
    }
    return kIOReturnSuccess;
  }
  bool pooled;
  const uint64_t takeStart = hostPerfNow ();
  const UfsSlot slot = hostSlotTake (&pooled, preferRead);
  hostPerfSpan (kUfsPerfTake, takeStart, 0);
  const uint64_t commandStart = hostPerfNow ();
  gRootDiagnostic.lba = lba;
  uint8_t cdb[10] = { 0x28, 0, uint8_t (lba >> 24), uint8_t (lba >> 16), uint8_t (lba >> 8), uint8_t (lba),
                      0, uint8_t (blocks >> 8), uint8_t (blocks), 0 };
  uint32_t scsi = 0;
  IOReturn status;
  for (unsigned attempt = 0;; ++attempt) {
    status = hostScsiDir (slot, lun, cdb, 10, 2, blocks * 4096U, 1000000, &scsi, prds ? prd : nullptr, prds, prds ? dst : nullptr, false, prds ? live : nullptr);
    if (!hostRetryable (status, scsi, attempt)) break;
  }
  if (status == kIOReturnSuccess && !prds) {
    const uint64_t copyStart = hostPerfNow ();
    memcpy (dst, slot.data, blocks * 4096U);
    hostPerfSpan (kUfsPerfSlotCopy, copyStart, blocks * 4096U);
  }
  hostSlotGive (slot, pooled);
  hostPerfSpan (prds ? kUfsPerfCommandZc : kUfsPerfCommand, commandStart, blocks * 4096U);
  return status;
}

// UniXNU-piano, native-ufs-direct=1: a window read DMAs straight into the client's pages. hostPrdsFromSegments builds the PRDT of
// `bytes` at `offset` of a client buffer from its physical segments (segments(at, &length): the address of byte `at` and how many bytes
// follow contiguously; 0: none). It qualifies only when every segment starts on a page and every piece is whole pages (so the caller's
// cache maintenance never shares a line with other data), every address is below `limit` (the stream's reach) and the table fits
// kMaxPrds entries of at most kPrdMax; 0 otherwise (the caller then reads through its bounce). Adjacent segments merge.
template <class Segments>
static unsigned hostPrdsFromSegments (Segments &segments, uint64_t offset, uint64_t bytes, UfsPrd *prd, uint64_t limit)
{
  if (!bytes || (bytes & 4095) || bytes > kXferMax) return 0;
  unsigned count = 0;
  for (uint64_t at = 0; at < bytes;) {
    uint64_t length = 0;
    const uint64_t address = segments (offset + at, &length);
    if (!address || (address & 4095) || length < 4096) return 0;
    if (length > bytes - at) length = bytes - at;
    if ((length & 4095) || address >= limit || limit - address < length) return 0;
    for (uint64_t done = 0; done < length;) {
      const uint64_t piece = length - done;
      if (count && prd[count - 1].addr + prd[count - 1].bytes == address + done && prd[count - 1].bytes < kPrdMax) {
        const uint64_t room = kPrdMax - prd[count - 1].bytes, take = piece < room ? piece : room;
        prd[count - 1].bytes += static_cast<uint32_t> (take);
        done += take;
      } else {
        if (count == kMaxPrds) return 0;
        const uint64_t take = piece < kPrdMax ? piece : kPrdMax;
        prd[count].addr = address + done;
        prd[count].bytes = static_cast<uint32_t> (take);
        ++count;
        done += take;
      }
    }
    at += length;
  }
  return count;
}

// READ(10) of `blocks` 4096-byte blocks into the physical pages of `prd` (hostPrdsFromSegments): one command, busy retries as
// hostRead4k. The caller cleans the pages before and invalidates them after (dataSynced); nothing is copied.
// *live (when given): set when the read's own command was rung and did not complete (hostAwait): its pages may still be the
// controller's (review H1, 2026-11-14: only then may a caller hold them).
// *issued: whether any attempt rang the doorbell, including attempts that completed and were retried.
static IOReturn hostReadPrd (uint8_t lun, uint64_t lba, uint32_t blocks, const UfsPrd *prd, unsigned prds, bool *live,
                             bool *issued = nullptr)
{
  if (live) *live = false;
  if (issued) *issued = false;
  if (!gHost.ready || !live || !prd || !prds || prds > kMaxPrds || blocks > kXferMax / 4096 || !ufsRangeFitsRead10 (lba, blocks))
    return kIOReturnBadArgument;
  uint64_t sum = 0;
  for (unsigned i = 0; i < prds; ++i) sum += prd[i].bytes;
  if (sum != uint64_t (blocks) * 4096) return kIOReturnBadArgument;
  bool pooled;
  const uint64_t takeStart = hostPerfNow ();
  const UfsSlot slot = hostSlotTake (&pooled);
  hostPerfSpan (kUfsPerfTake, takeStart, 0);
  const uint64_t commandStart = hostPerfNow ();
  gRootDiagnostic.lba = lba;
  uint8_t cdb[10] = { 0x28, 0, uint8_t (lba >> 24), uint8_t (lba >> 16), uint8_t (lba >> 8), uint8_t (lba),
                      0, uint8_t (blocks >> 8), uint8_t (blocks), 0 };
  uint32_t scsi = 0;
  IOReturn status;
  for (unsigned attempt = 0;; ++attempt) {
    uint64_t deadline = 0;
    status = hostScsiIssue (slot, lun, cdb, 10, 2, blocks * 4096U, 1000000, &deadline, &scsi, prd, prds, nullptr, true);
    if (status == kIOReturnSuccess) {
      if (issued) *issued = true;
      status = hostScsiAwait (slot, lun, 2, blocks * 4096U, deadline, &scsi, nullptr, true, live);
    }
    if (!hostRetryable (status, scsi, attempt)) break;
  }
  hostSlotGive (slot, pooled);
  hostPerfSpan (kUfsPerfCommandDirect, commandStart, blocks * 4096U);
  return status;
}

#include "StoreWindow.h"

// ---- LUN 0 write windows -------------------------------------------------------------------------------------------
// Callers validate the layout before opening a write window. The transport checks every WRITE(10) against the open windows.
static UfsAtomicField<bool, true> gStoreOpen, gLogOpen, gSharedOpen;
static uint64_t gStoreFirst = 0, gStoreBlocks = 0, gLogFirst = 0, gLogBlocks = 0;
static StoreWindow gSharedWindow;

static bool hostSharedOpen (StoreWindow window)
{
  if (gSharedOpen || !ufsRangeFitsRead10 (window.first, window.blocks) ||
      (gStoreOpen && window.overlaps (gStoreFirst, gStoreBlocks)) ||
      (gLogOpen && window.overlaps (gLogFirst, gLogBlocks))) return false;
  gSharedWindow = window;
  gSharedOpen = true;
  return true;
}

static bool hostLogOpen (uint64_t first, uint64_t blocks)
{
  if (gLogOpen || !ufsRangeFitsRead10 (first, blocks) || (gSharedOpen && gSharedWindow.overlaps (first, blocks))) return false;
  if (gStoreOpen && first < gStoreFirst + gStoreBlocks && gStoreFirst < first + blocks) return false;
  gLogFirst = first;
  gLogBlocks = blocks;
  gLogOpen = true;
  return true;
}

#if defined(NATIVE_UFS_UNVERIFIED_ROOT) && NATIVE_UFS_UNVERIFIED_ROOT
// UniXNU-piano development build: the root windows are written in place, as k27's virtio disks are in the VM.
struct UfsDevWritable { uint64_t first, blocks; };
static UfsDevWritable gDevWritable[4];
static unsigned gDevWritableCount = 0;
static bool hostDevWritableOpen (uint64_t first, uint64_t blocks)
{
  if (gDevWritableCount >= 4 || !ufsRangeFitsRead10 (first, blocks)) return false;
  gDevWritable[gDevWritableCount++] = { first, blocks };
  return true;
}
#endif

static bool hostInWindow (uint64_t lba, uint32_t blocks, bool shared = false)
{
  if (shared) return gSharedOpen && lba >= gSharedWindow.first && gSharedWindow.contains (lba - gSharedWindow.first, blocks);
#if defined(NATIVE_UFS_UNVERIFIED_ROOT) && NATIVE_UFS_UNVERIFIED_ROOT
  for (unsigned i = 0; i < gDevWritableCount; ++i)
    if (lba >= gDevWritable[i].first && lba - gDevWritable[i].first < gDevWritable[i].blocks &&
        blocks <= gDevWritable[i].blocks - (lba - gDevWritable[i].first)) return true;
#endif
  if (gStoreOpen && lba >= gStoreFirst && lba - gStoreFirst < gStoreBlocks && blocks <= gStoreBlocks - (lba - gStoreFirst)) return true;
  return gLogOpen && lba >= gLogFirst && lba - gLogFirst < gLogBlocks && blocks <= gLogBlocks - (lba - gLogFirst);
}

static bool hostStoreOpen (uint64_t first, uint64_t blocks)
{
  if (gStoreOpen || !ufsRangeFitsRead10 (first, blocks) || (gSharedOpen && gSharedWindow.overlaps (first, blocks))) return false;
  if (gLogOpen && first < gLogFirst + gLogBlocks && gLogFirst < first + blocks) return false;
  gStoreFirst = first;
  gStoreBlocks = blocks;
  gStoreOpen = true;
  return true;
}

// WRITE(10) of `blocks` 4096-byte blocks from src to lba on LUN 0; the range must lie inside one open window.
static IOReturn hostWrite4k (uint8_t lun, uint64_t lba, uint32_t blocks, const void *src, bool fua = false,
                            bool *live = nullptr, bool shared = false)
{
  if (live) *live = false;
  if (!gHost.ready || !src || !blocks || blocks > kXferMax / 4096 || lun != 0 || !hostInWindow (lba, blocks, shared)) {
    return kIOReturnBadArgument;
  }
  UfsPrd prd[kMaxPrds];
  const unsigned prds = live ? hostBuildPrds (src, uint64_t (blocks) * 4096, prd) : 0;
  if (!prds && blocks > kDataMax / 4096) {
    for (uint32_t done = 0; done < blocks; done += kDataMax / 4096) {
      const uint32_t chunk = blocks - done > kDataMax / 4096 ? kDataMax / 4096 : blocks - done;
      IOReturn status = hostWrite4k (lun, lba + done, chunk, static_cast<const uint8_t *> (src) + uint64_t (done) * 4096,
                                    fua, live, shared);
      if (status != kIOReturnSuccess) return status;
    }
    return kIOReturnSuccess;
  }
  bool pooled;
  const UfsSlot slot = hostSlotTake (&pooled);
  gRootDiagnostic.lba = lba;
  if (!prds) {
    // The transport may have been quarantined while this writer waited.
    if (!hostClearUcd (slot)) {
      hostSlotGive (slot, pooled);
      return kIOReturnNotReady;
    }
    memcpy (slot.data, src, blocks * 4096U);
  }
  uint8_t cdb[10] = { 0x2a, uint8_t (fua ? 0x08 : 0), uint8_t (lba >> 24), uint8_t (lba >> 16), uint8_t (lba >> 8), uint8_t (lba),
                      0, uint8_t (blocks >> 8), uint8_t (blocks), 0 };
  uint32_t scsi = 0;
  IOReturn status;
  for (unsigned attempt = 0;; ++attempt) {
    status = hostScsiDir (slot, 0, cdb, 10, 1, blocks * 4096U, 2000000, &scsi, prds ? prd : nullptr, prds, prds ? src : nullptr, false, prds ? live : nullptr);
    if (!hostRetryable (status, scsi, attempt)) break;
  }
  hostSlotGive (slot, pooled);
  return status;
}

// ---- Two-phase store commands (data-store-split) ---------------------------------------------------------------------
// hostRead4k and hostWrite4k start one command and wait for it. A caller that wants several commands of one request in flight
// starts each with hostStoreBegin and collects it with hostStoreEnd. The command is the same READ(10)/WRITE(10), zero copy only
// (the buffer is the caller's own stage, which it can quarantine), on a slot from the pool.
// A free slot is taken without waiting: a thread that already holds slots must never sleep for another one (with few slots it
// could wait for itself). No free slot, a held queue or the panic path: not started, and the caller uses the one-command call.
// UniXNU-piano 2026-11-29 (ufs-slots): `spare` (an extra command of a caller that already has one in flight) also leaves gSlotReserve
// free slots to the others.
static bool hostSlotTryTake (UfsSlot *slot, bool spare = false)
{
  if (gHostPanic) return false;
  IOLockLock (gSlotLock);
  bool free = !hostShuttingDown () && !gHostHeld && gSlotFree && !gSlotWaitHead;
  if (free && spare && static_cast<unsigned> (__builtin_popcount (gSlotFree)) <= gSlotReserve) {
    free = false;
    ++gSlotTakeStats.spareRefused;
  }
  if (free) {
    const unsigned index = static_cast<unsigned> (__builtin_ctz (gSlotFree));
    gSlotFree &= ~(1U << index);
    hostSlotTaken (index);
    *slot = ufsSlot (index);
  }
  IOLockUnlock (gSlotLock);
  return free;
}

// ShengUfs d759bb1's runtime descriptor read, using Piano's spare-slot policy and response parser.
static UfsAtomicField<bool, true> gRuntimeQueryEnabled;
static IOReturn hostQueryReadDesc (uint8_t idn, uint8_t index, uint8_t *out, uint32_t maxBytes, uint32_t *actualBytes)
{
  if (actualBytes) *actualBytes = 0;
  if (!out || !maxBytes || maxBytes > 512 - 32) return kIOReturnBadArgument;
  if (!gRuntimeQueryEnabled || !gHost.ready || gHost.poisoned) return kIOReturnNotReady;
  UfsSlot slot;
  if (!hostSlotTryTake (&slot, true)) return kIOReturnBusy;
  unsigned length = 0;
  const IOReturn status = hostQueryDescriptorOn (slot, static_cast<uint8_t> (slot.entry), idn, index, out, maxBytes, &length, true);
  hostSlotGive (slot, true);
  if (actualBytes) *actualBytes = length;
  return status;
}

struct UfsStoreOp {
  UfsSlot slot;
  uint64_t deadline, started;
  const void *buffer;
  uint32_t blocks;
  uint8_t cdb[10];
  bool write;
  bool pages;            // ufs-qos, data-store-zero-copy: the data is a client's pages (`source` at `sourceOffset`), cleaned by the caller
  void *source;
  uint64_t sourceOffset;
};

// kIOReturnSuccess: the command is in flight and op must be passed to hostStoreEnd. kIOReturnBusy: not started and nothing changed
// (no free slot, or the buffer does not qualify for zero copy). Any other status: refused before the doorbell; the buffer was
// never the controller's.
static IOReturn hostStoreBegin (UfsStoreOp &op, uint64_t lba, uint32_t blocks, const void *buffer, bool write, bool fua,
                                bool spare = false, bool detached = false)
{
  if (!gHost.ready || !buffer || !blocks || blocks > kXferMax / 4096 ||
      (write ? !hostInWindow (lba, blocks) : !ufsRangeFitsRead10 (lba, blocks))) return kIOReturnBadArgument;
  UfsPrd prd[kMaxPrds];
  const unsigned prds = hostBuildPrds (buffer, uint64_t (blocks) * 4096, prd);
  if (!prds || !hostSlotTryTake (&op.slot, spare)) return kIOReturnBusy;
  op.pages = false;
  op.source = nullptr;
  op.buffer = buffer;
  op.blocks = blocks;
  op.write = write;
  const uint8_t cdb[10] = { uint8_t (write ? 0x2a : 0x28), uint8_t (write && fua ? 0x08 : 0), uint8_t (lba >> 24), uint8_t (lba >> 16),
                            uint8_t (lba >> 8), uint8_t (lba), 0, uint8_t (blocks >> 8), uint8_t (blocks), 0 };
  memcpy (op.cdb, cdb, sizeof (cdb));
  gRootDiagnostic.lba = lba;
  uint32_t scsi = 0;
  if (detached) __atomic_or_fetch (&gDetached, op.slot.bit, __ATOMIC_RELAXED);
  const IOReturn status = hostScsiIssue (op.slot, 0, op.cdb, 10, write ? 1 : 2, blocks * 4096U, write ? 2000000 : 1000000,
                                         &op.deadline, &scsi, prd, prds, buffer);
  if (status != kIOReturnSuccess) {
    __atomic_and_fetch (&gDetached, ~op.slot.bit, __ATOMIC_RELAXED);
    hostSlotGive (op.slot, true);
  }
  return status;
}

// Waits for the command, with the busy retries of the one-command calls, and gives the slot back. *live as hostAwait.
static IOReturn hostStoreEnd (UfsStoreOp &op, bool *live)
{
  *live = false;
  __atomic_and_fetch (&gDetached, ~op.slot.bit, __ATOMIC_RELAXED);   // collected now: waited for again
  const unsigned direction = op.write ? 1 : 2;
  const uint32_t bytes = op.blocks * 4096U;
  uint32_t scsi = 0;
  IOReturn status = hostScsiAwait (op.slot, 0, direction, bytes, op.deadline, &scsi, op.buffer, false, live);
  for (unsigned attempt = 0; hostRetryable (status, scsi, attempt); ++attempt) {
    UfsPrd prd[kMaxPrds];
    const unsigned prds = hostBuildPrds (op.buffer, bytes, prd);
    if (!prds) { status = kIOReturnIOError; break; }
    status = hostScsiDir (op.slot, 0, op.cdb, 10, direction, bytes, op.write ? 2000000 : 1000000, &scsi, prd, prds, op.buffer, false,
                          live);
  }
  hostSlotGive (op.slot, true);
  return status;
}

// UniXNU-piano 2026-11-29 (ufs-qos, data-store-zero-copy): one store command straight in or out of a client's pages, no stage, no
// copy. `segments(at, &length)` gives the physical address of the client's byte `at` (from the command's start) and how many bytes
// follow contiguously (hostPrdsFromSegments: whole pages below `limit` only); `flush(prd, prds)` cleans and invalidates them to the
// point of coherency (before the command; after a read again). *notLendable: the pages do not qualify, nothing happened (the caller
// uses its stage). kIOReturnBusy: no free slot (a spare take leaves the reserve), nothing happened. A command that may still own the
// pages (*live at the end) leaves them to the caller to keep wired for good.
template <class Segments, class Flush>
static IOReturn hostStoreBeginPages (UfsStoreOp &op, uint64_t lba, uint32_t blocks, Segments &segments, Flush &flush, uint64_t limit,
                                     bool write, bool fua, bool spare, bool *notLendable)
{
  *notLendable = false;
  if (!gHost.ready || !blocks || blocks > kXferMax / 4096 ||
      (write ? !hostInWindow (lba, blocks) : !ufsRangeFitsRead10 (lba, blocks))) return kIOReturnBadArgument;
  UfsPrd prd[kMaxPrds];
  const unsigned prds = hostPrdsFromSegments (segments, 0, uint64_t (blocks) * 4096, prd, limit);
  if (!prds) { *notLendable = true; return kIOReturnBusy; }
  if (!hostSlotTryTake (&op.slot, spare)) return kIOReturnBusy;
  op.pages = true;
  op.buffer = nullptr;
  op.blocks = blocks;
  op.write = write;
  const uint8_t cdb[10] = { uint8_t (write ? 0x2a : 0x28), uint8_t (write && fua ? 0x08 : 0), uint8_t (lba >> 24), uint8_t (lba >> 16),
                            uint8_t (lba >> 8), uint8_t (lba), 0, uint8_t (blocks >> 8), uint8_t (blocks), 0 };
  memcpy (op.cdb, cdb, sizeof (cdb));
  gRootDiagnostic.lba = lba;
  flush (prd, prds);
  uint32_t scsi = 0;
  const IOReturn status = hostScsiIssue (op.slot, 0, op.cdb, 10, write ? 1 : 2, blocks * 4096U, write ? 2000000 : 1000000,
                                         &op.deadline, &scsi, prd, prds, nullptr, true);
  if (status != kIOReturnSuccess) hostSlotGive (op.slot, true);
  return status;
}

template <class Segments, class Flush>
static IOReturn hostStoreEndPages (UfsStoreOp &op, Segments &segments, Flush &flush, uint64_t limit, bool *live)
{
  *live = false;
  const unsigned direction = op.write ? 1 : 2;
  const uint32_t bytes = op.blocks * 4096U;
  uint32_t scsi = 0;
  UfsPrd prd[kMaxPrds];
  IOReturn status = hostScsiAwait (op.slot, 0, direction, bytes, op.deadline, &scsi, nullptr, true, live);
  for (unsigned attempt = 0; hostRetryable (status, scsi, attempt); ++attempt) {
    const unsigned prds = hostPrdsFromSegments (segments, 0, bytes, prd, limit);
    if (!prds) { status = kIOReturnIOError; break; }
    flush (prd, prds);
    status = hostScsiDir (op.slot, 0, op.cdb, 10, direction, bytes, op.write ? 2000000 : 1000000, &scsi, prd, prds, nullptr, true,
                          live);
  }
  if (!*live && !op.write) {
    const unsigned prds = hostPrdsFromSegments (segments, 0, bytes, prd, limit);
    if (prds) flush (prd, prds);   // what the controller wrote, past any line the CPU fetched meanwhile
    else status = kIOReturnIOError;
  }
  hostSlotGive (op.slot, true);
  return status;
}

// A suspend drains all slots and flushes the LUN if any of its windows take writes.
static bool hostAnyWritable (void)
{
#if defined(NATIVE_UFS_UNVERIFIED_ROOT) && NATIVE_UFS_UNVERIFIED_ROOT
  return gStoreOpen || gLogOpen || gSharedOpen || gDevWritableCount;
#else
  return gStoreOpen || gLogOpen || gSharedOpen;
#endif
}

// SYNCHRONIZE CACHE(10) for the whole LUN through `slot`, with the busy retries (RootPower.h's suspend uses slot 0 directly: the
// pool is held and drained then).
static IOReturn hostSyncOn (const UfsSlot &slot, uint32_t timeoutUs = 10000000, bool retry = true)
{
  uint8_t cdb[10] = { 0x35 };
  uint32_t scsi = 0;
  IOReturn status;
  for (unsigned attempt = 0;; ++attempt) {
    status = hostScsiDir (slot, 0, cdb, 10, 0, 0, timeoutUs, &scsi);
    if (!retry || !hostRetryable (status, scsi, attempt)) break;
  }
  return status;
}

// SYNCHRONIZE CACHE(10) for the whole LUN: every write that completed before this call is on the medium when it returns.
static IOReturn hostSyncCache (void)
{
  if (!gHost.ready || !hostAnyWritable ()) return kIOReturnNotReady;
  bool pooled;
  const UfsSlot slot = hostSlotTake (&pooled);
  const IOReturn status = hostSyncOn (slot);
  hostSlotGive (slot, pooled);
  return status;
}

