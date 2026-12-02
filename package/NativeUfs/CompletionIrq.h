// SPDX-License-Identifier: BSD-2-Clause-Patent
// CompletionIrq.h: completion by the controller's interrupt for the legacy request list (UniXNU-piano, native-ufs-irq=1).
// Written for UniXNU-piano. Linux ufshcd (ufshcd_intr, ufshcd_transfer_req_compl) was read as the specification of the hardware's
// behaviour only; nothing is taken from its code. Include after TransferPoll.h (kUfsFatalStatus).
//
// The controller raises its one line (SM8750: GIC SPI 265, level high) while (IS & IE) is not zero. With IE = UTRCS | the fatal
// bits, a command whose request list entry carries the I bit sets IS.UTRCS when it completes. The handler runs in primary interrupt
// context and must deassert the line: it clears UTRCS (write one to clear) and then finds the commands that finished as "rung by us
// and the doorbell bit clear"; a completion after the clear sets UTRCS again, so none is lost between the two reads. A fatal status
// is not cleared (it is the evidence the waiters quarantine the transport on): the handler masks the source (IE = 0), turns the mode
// off and wakes every waiter.
//
// Nothing here completes a command. A waiter still polls its own doorbell bit and its entry's OCS (TransferPoll.h); the interrupt
// only replaces the 2 us spin between two polls by a sleep that ends when the handler announces the entry, or after a timeout. So a
// lost interrupt costs time, never a command, and the mode can be switched off at any moment (the sleepers time out and poll).
//
// The pure parts (the handler, the wait policy, the mode, the counters) take a Port, so the host tests run this file as it is:
//   handler side   uint32_t status(); void ack(uint32_t bits); uint32_t doorbell(); void enable(uint32_t ie); uint64_t now();
//                  void aggrReset();                 reset the aggregation counter and timer (ufs-iacr, only when armed)
//                  void completed(unsigned entry);   bump the entry's completion count and wake its waiter
//                  void uicDone();                   announce the UIC command's completion (UCCS): wake its waiter
//                  bool stray();                     an entry with nothing to deassert; true once the line has been disabled
//   waiter side    bool canBlock(); uint64_t spinTicks(); uint64_t micros(uint64_t ticks); void spin();
//                  bool block(unsigned entry, uint32_t seen, uint32_t us);   true: the entry's completion count is not `seen`
//                  void nap(unsigned entry, uint32_t seen, uint64_t ticks);   auto's lead: block on a precise timer of `ticks`
//                                                                             (also ended by the entry's announce)
//                  bool finished(unsigned entry);    the entry's doorbell bit is clear and its completion status is written
#pragma once
#include <stdint.h>
#include <stddef.h>

static constexpr uint32_t kUfsIrqUtrcs = 1U;
// UniXNU-piano 2026-12-01 (k11-ufs-irq): IS.UCCS (UIC command complete: DME_GET and the link commands, one at a time under the
// host lock) on the same line: the handler acknowledges it and announces the completion to the UIC waiter; the waiter sleeps
// on that announce instead of the yield-spin to the same bounded deadline (RootQueue.h's hostWaitRegister was its poll).
static constexpr uint32_t kUfsIrqUccs = 1U << 10;
static constexpr uint32_t kUfsIrqSources = kUfsIrqUtrcs | kUfsIrqUccs | kUfsFatalStatus;
// A sleep ends after half the time the command has already run, at least 1 ms and at most 8 ms: a completion whose interrupt never
// came is found then, and a command of seconds (SYNCHRONIZE CACHE) does not wake a thread every millisecond.
static constexpr uint32_t kUfsIrqNapMinUs = 1000, kUfsIrqNapMaxUs = 8000;
// This many timeouts in a row that found a finished command the handler never announced, with no announced wake between them:
// the line does not deliver. The mode goes off (IE = 0) and every wait polls as without the switch.
static constexpr uint32_t kUfsIrqMissLimit = 8;
// UniXNU-piano 2026-11-29 (ufs-qos, replacing ufs-slots' first rule): native-ufs-irq-spin=auto. A small command (at most
// UfsIrqCore::autoBytes, default 16 KiB) spins (polls between two reads of its doorbell bit) up to its expected service time and then
// sleeps; nothing else spins. Expected service time: the average (1/8 per sample) of the waits of small commands, from the wait's start
// to the poll that found the command complete (ufsIrqObserve, every small wait), plus a quarter and a margin, at most autoCapTicks;
// before the first sample autoInitTicks. Only while at most autoInflight commands are in flight (at QD8 the cores are better spent: the
// tablet's 11-29 bench: sleeping 74282 IOPS at 4.1 cores against spinning 70840 at 6.3) and fewer than kUfsIrqSpinners waits spin.
// autoLeadTicks > 0: the wait first naps on a precise timer (also ended by the interrupt) until `lead` before its expected completion,
// then spins: the latency of the spin, the CPU of a sleep for most of the wait.
// The first rule (spin while the measured hand-off was longer than the measured device time) never spun on the tablet: the hand-off
// measured from the handler's announce misses the cost that matters (the interrupt's own delivery to a vCPU in WFI and the idle exit).
// ufs-defaults (2026-11-29, from the tablet's combined12 bench): a second class, a command of at most autoAloneBytes (128 KiB) that is
// the only one waited for (a page-in, a QD1 read or write of up to one stage), spins too, to 3/2 of its own measured service time +
// 16 us (cap 300 us): cmp's 64-128 KiB page-ins slept in "full" (139597 sleeps) and the row went 30.0 -> 37.0 s. A split request's
// lanes are never alone, so they keep sleeping (seqr 4M QD1 at 0.19 cores). "In flight" counts only commands somebody waits for: a
// pipelined write's command (data-store-pipeline) sits uncollected until it is reaped and no longer counts (hostCommandsWaited).
// The small class's budget is 3/2 of its service time + 16 us (was 5/4 + 8: randw 4K QD1 read 3.7 % under spin 200).
static constexpr uint32_t kUfsIrqSmallBytes = 16384;
static constexpr uint32_t kUfsIrqAloneBytes = 131072;
static constexpr uint32_t kUfsIrqSpinners = 2;
static constexpr uint32_t kUfsIrqAutoSpinMaxUs = 150;     // cap of the small class's spin
static constexpr uint32_t kUfsIrqAutoAloneMaxUs = 300;    // cap of the alone class's spin
static constexpr uint32_t kUfsIrqAutoInitUs = 80;         // spin before the first sample (small)
static constexpr uint32_t kUfsIrqAutoAloneInitUs = 200;   // ... (alone)
static constexpr uint32_t kUfsIrqAutoMarginUs = 16;       // added to expected * 3/2
static constexpr uint32_t kUfsIrqAutoInflight = 2;

enum : uint32_t {
  kUfsIrqNever = 0,     // not requested, or the attach or its proof was refused: nothing was changed
  kUfsIrqOn,
  kUfsIrqSwitchedOff,   // the live switch
  kUfsIrqQuiesced,      // a system sleep
  kUfsIrqLost,          // kUfsIrqMissLimit misses in a row
  kUfsIrqStorm,         // the storm guard disabled the line at the distributor
  kUfsIrqFatal          // the controller reported a fatal status
};

struct UfsIrqStats {
  // handler
  uint64_t entries, strays, acks, completions, fatal;
  uint64_t perEntry[6];        // handler entries that announced 0, 1, 2, 3-4, 5-8, 9+ commands
  // waiters
  uint64_t polls;              // waits that spun (the spin budget, or a caller that cannot block)
  uint64_t sleeps, sleptTicks; // waits that slept and for how long: the time the polling path spins a core
  uint64_t wokeIrq, wokeTimeout, misses, fallbacks;
  uint64_t wakeTicks, wakeMaxTicks;   // from the handler's announce to the waiter running again
  // UniXNU-piano 2026-11-29 (ufs-slots)
  uint64_t spinTicks;                 // time in the spins of the waits that spun with the mode on (the budget, or auto's choice)
  uint64_t autoSpins, autoSleeps;     // auto: polls spun by its choice / small waits that slept (past the budget or not eligible)
  uint64_t autoCapped;                // auto: polls that would have spun, but kUfsIrqSpinners waits were spinning: slept instead
  uint64_t autoNaps, autoDeep;        // auto with a lead: naps taken; small waits not spun because more than autoInflight were in flight
  uint64_t uic;                       // handler entries that acknowledged a UCCS (a UIC command's completion, k11-ufs-irq)
};

struct UfsIrqCore {
  uint32_t notified;       // doorbell bits the handler has counted; an entry's bit is cleared before its next doorbell (counters only)
  uint64_t stamp[32];      // when each entry was announced
  uint32_t missRun;
  uint32_t failed;         // kUfsIrqStorm or kUfsIrqFatal: final
  bool armed, wanted, quiesced, lost, on;
  UfsIrqStats stats;
  // UniXNU-piano 2026-11-29 (ufs-slots): native-ufs-irq-spin=auto (the averages are kept in every mode: the counters show them).
  bool autoSpin;
  uint64_t autoCapTicks;              // the spin's cap in the port's ticks (kUfsIrqAutoSpinMaxUs; set with autoSpin)
  uint64_t autoInitTicks, autoMarginTicks, autoLeadTicks;   // in ticks; lead 0: spin from the start
  uint32_t autoBytes, autoInflight;   // the small commands; the most in flight for a spin
  uint32_t autoAloneBytes;            // ufs-defaults: the alone class (0: none)
  uint64_t autoAloneCapTicks, autoAloneInitTicks;
  uint64_t wakeEwma, smallEwma;       // ticks: the hand-off after an announce; a small command's service time (ufsIrqObserve)
  uint64_t aloneEwma;                 // ticks: an alone command's service time
  uint32_t spinning;                  // waits inside a spin now
};

static inline void ufsIrqBump (uint64_t &counter, uint64_t by = 1) { __atomic_fetch_add (&counter, by, __ATOMIC_RELAXED); }
static inline uint64_t ufsIrqRead (const uint64_t &counter) { return __atomic_load_n (&counter, __ATOMIC_RELAXED); }
static inline bool ufsIrqOn (const UfsIrqCore &c) { return __atomic_load_n (&c.on, __ATOMIC_ACQUIRE); }
static inline bool ufsIrqArmed (const UfsIrqCore &c) { return __atomic_load_n (&c.armed, __ATOMIC_ACQUIRE); }

static inline uint32_t ufsIrqState (const UfsIrqCore &c)
{
  if (!ufsIrqArmed (c)) return kUfsIrqNever;
  if (const uint32_t failed = __atomic_load_n (&c.failed, __ATOMIC_ACQUIRE)) return failed;
  if (__atomic_load_n (&c.lost, __ATOMIC_ACQUIRE)) return kUfsIrqLost;
  if (__atomic_load_n (&c.quiesced, __ATOMIC_ACQUIRE)) return kUfsIrqQuiesced;
  if (!__atomic_load_n (&c.wanted, __ATOMIC_ACQUIRE)) return kUfsIrqSwitchedOff;
  return kUfsIrqOn;
}
static inline const char *ufsIrqStateName (uint32_t state)
{
  static const char *const names[] = { "never", "on", "switched-off", "quiesced", "lost", "storm", "fatal" };
  return state < sizeof (names) / sizeof (names[0]) ? names[state] : "?";
}

// Before an entry's doorbell: forget its last announce. The caller rings the doorbell next and only then adds the bit to its
// outstanding mask; the handler reads that mask before the doorbell register, so an entry is announced only when its doorbell bit
// was set by a command and is clear again (never for a command that is prepared and not rung yet).
static inline void ufsIrqBeforeDoorbell (UfsIrqCore &c, uint32_t bit) { __atomic_and_fetch (&c.notified, ~bit, __ATOMIC_RELEASE); }

// The mode from its inputs, and IE with it. Thread context, one caller at a time (the handler only ever turns the mode off, and an
// entry that finds the mode off masks the source again, so a race with it ends off). True: on.
template <class Port>
static bool ufsIrqApply (Port &port, UfsIrqCore &c)
{
  const bool on = ufsIrqState (c) == kUfsIrqOn;
  if (on) {
    __atomic_store_n (&c.missRun, 0U, __ATOMIC_RELEASE);
    __atomic_store_n (&c.on, true, __ATOMIC_RELEASE);
    port.enable (kUfsIrqSources);
  } else {
    port.enable (0);
    __atomic_store_n (&c.on, false, __ATOMIC_RELEASE);
  }
  return on;
}

// The handler (primary interrupt context: no lock, no log). `outstanding`: the doorbell bits rung and not yet collected.
template <class Port>
static void ufsIrqService (Port &port, UfsIrqCore &c, const volatile uint32_t *outstanding)
{
  ufsIrqBump (c.stats.entries);
  if (!ufsIrqOn (c)) {
    // Off (the switch, a sleep, a fallback): whatever raised the line, mask it at the source.
    port.enable (0);
    ufsIrqBump (c.stats.strays);
    port.stray ();
    return;
  }
  const uint32_t status = port.status ();
  if (status & kUfsFatalStatus) {
    ufsIrqBump (c.stats.fatal);
    __atomic_store_n (&c.failed, uint32_t (kUfsIrqFatal), __ATOMIC_RELEASE);
    __atomic_store_n (&c.on, false, __ATOMIC_RELEASE);
    port.enable (0);
    port.uicDone ();   // a UIC waiter rechecks at once and finds the fatal with its command's own checks
    for (uint32_t all = __atomic_load_n (outstanding, __ATOMIC_ACQUIRE); all; all &= all - 1)
      port.completed (static_cast<unsigned> (__builtin_ctz (all)));
    return;
  }
  const uint32_t sources = status & (kUfsIrqUtrcs | kUfsIrqUccs);
  if (!sources) {
    ufsIrqBump (c.stats.strays);
    if (port.stray ()) {
      __atomic_store_n (&c.failed, uint32_t (kUfsIrqStorm), __ATOMIC_RELEASE);
      __atomic_store_n (&c.on, false, __ATOMIC_RELEASE);
      port.enable (0);
    }
    return;
  }
  port.ack (sources);
  if (status & kUfsIrqUccs) {
    // The UIC command's completion (one at a time under the host lock, so the announce is its waiter's): acknowledged,
    // counted (stats.uic, not acks: the start's proof reads acks, and that proof is a UTP command's), waiter woken.
    ufsIrqBump (c.stats.uic);
    port.uicDone ();
  }
  if (!(status & kUfsIrqUtrcs)) return;
  ufsIrqBump (c.stats.acks);
  // ufs-iacr: the aggregation counter and timer reset before the doorbell is read, so every completion already finished
  // is counted in this batch (Linux ufshcd_reset_intr_aggr ahead of ufshcd_poll). The port writes only when aggregation
  // is armed (native-ufs-iacr=1).
  port.aggrReset ();
  // The outstanding mask first, the doorbell register second (ufsIrqBeforeDoorbell).
  const uint32_t rung = __atomic_load_n (outstanding, __ATOMIC_ACQUIRE);
  const uint32_t done = rung & ~port.doorbell ();
  // Counted and stamped once per command (`notified`); woken every time. The wake must not depend on `notified`: a handler entry
  // that is delayed between the two lines above and this one can mark the entry's NEXT command (its waiter found the first by
  // polling and rang again), and a wake that was then withheld at the real completion would be lost. A second wake of a finished
  // entry nobody waits for costs nothing, and a waiter woken early polls and sleeps again.
  const uint32_t fresh = done & ~__atomic_fetch_or (&c.notified, done, __ATOMIC_ACQ_REL);
  const unsigned count = static_cast<unsigned> (__builtin_popcount (fresh));
  ufsIrqBump (c.stats.perEntry[count <= 2 ? count : count <= 4 ? 3 : count <= 8 ? 4 : 5]);
  if (count) {
    ufsIrqBump (c.stats.completions, count);
    const uint64_t now = port.now ();
    for (uint32_t bits = fresh; bits; bits &= bits - 1) __atomic_store_n (&c.stamp[__builtin_ctz (bits)], now, __ATOMIC_RELEASE);
  }
  for (uint32_t bits = done; bits; bits &= bits - 1) port.completed (static_cast<unsigned> (__builtin_ctz (bits)));
}

static inline void ufsIrqAverage (uint64_t &average, uint64_t sample)
{
  const uint64_t old = __atomic_load_n (&average, __ATOMIC_RELAXED);
  const uint64_t next = !old ? sample : sample >= old ? old + (sample - old) / 8 : old - (old - sample) / 8;
  __atomic_store_n (&average, next ? next : 1, __ATOMIC_RELAXED);
}

// native-ufs-irq-spin=auto: the spin budget of one wait (0: sleep at once) and its expected service time (*expected, ticks).
// `inflight`: the commands waited for now, this one included.
static inline uint64_t ufsIrqAutoBudget (const UfsIrqCore &c, uint32_t bytes, uint32_t inflight, uint64_t *expected)
{
  *expected = 0;
  if (!bytes) return 0;
  const uint32_t small = __atomic_load_n (&c.autoBytes, __ATOMIC_RELAXED), alone = __atomic_load_n (&c.autoAloneBytes, __ATOMIC_RELAXED);
  uint64_t service, cap;
  if (bytes <= (small ? small : kUfsIrqSmallBytes)) {
    if (inflight > __atomic_load_n (&c.autoInflight, __ATOMIC_RELAXED)) return 0;
    const uint64_t seen = __atomic_load_n (&c.smallEwma, __ATOMIC_RELAXED);
    service = seen ? seen : c.autoInitTicks;
    cap = c.autoCapTicks;
  } else if (bytes <= alone && inflight <= 1) {
    const uint64_t seen = __atomic_load_n (&c.aloneEwma, __ATOMIC_RELAXED);
    service = seen ? seen : c.autoAloneInitTicks;
    cap = c.autoAloneCapTicks;
  } else {
    return 0;
  }
  *expected = service;
  const uint64_t budget = service + service / 2 + c.autoMarginTicks;
  return budget < cap ? budget : cap;
}

// A finished wait (any mode): a command's service time, from the wait's start to the poll that found it complete, for its class
// (small; alone only when `inflight`, the commands waited for at its end with itself, is 1). A wait that slept on the interrupt
// ends late by the hand-off, so its sample is clipped to the class's cap: it can raise the budget only up to it.
static inline void ufsIrqObserve (UfsIrqCore &c, uint32_t bytes, uint64_t waited, uint64_t slept, uint32_t inflight = 1)
{
  if (!bytes || !waited) return;
  const uint32_t small = __atomic_load_n (&c.autoBytes, __ATOMIC_RELAXED), alone = __atomic_load_n (&c.autoAloneBytes, __ATOMIC_RELAXED);
  if (bytes <= (small ? small : kUfsIrqSmallBytes)) {
    if (slept && c.autoCapTicks && waited > c.autoCapTicks) waited = c.autoCapTicks;
    ufsIrqAverage (c.smallEwma, waited);
  } else if (bytes <= alone && inflight <= 1) {
    if (slept && c.autoAloneCapTicks && waited > c.autoAloneCapTicks) waited = c.autoAloneCapTicks;
    ufsIrqAverage (c.aloneEwma, waited);
  }
}

// Between two polls of the command in `entry` (`seen`: the entry's completion count read before the doorbell was polled; `started`:
// when its wait began). Off, inside the spin budget, or a caller that cannot block: the port's spin, as without the switch.
// UniXNU-piano 2026-11-29 (ufs-slots): `bytes` (the command's data size, 0 unknown) for native-ufs-irq-spin=auto, and *slept (when
// given) adds the time this call slept.
// ufs-qos: `inflight` (the commands in flight now, the waiter's included) for auto's rule.
template <class Port>
static void ufsIrqWait (Port &port, UfsIrqCore &c, unsigned entry, uint32_t seen, uint64_t started, uint32_t bytes = 0,
                        uint64_t *slept = nullptr, uint32_t inflight = 1)
{
  if (!ufsIrqOn (c)) { port.spin (); return; }
  const uint64_t before = port.now ();
  if (!port.canBlock ()) {
    ufsIrqBump (c.stats.polls);
    port.spin ();
    return;
  }
  const bool adaptive = __atomic_load_n (&c.autoSpin, __ATOMIC_RELAXED);
  uint64_t expected = 0;
  const uint64_t budget = adaptive ? ufsIrqAutoBudget (c, bytes, inflight, &expected) : port.spinTicks ();
  if (adaptive && budget) {
    // The lead: nap on a precise timer until `lead` before the expected completion (the interrupt ends it too), then spin.
    const uint64_t lead = __atomic_load_n (&c.autoLeadTicks, __ATOMIC_RELAXED);
    if (lead && expected > lead + (before - started) + c.autoMarginTicks / 2) {
      const uint64_t napTicks = expected - lead - (before - started);
      ufsIrqBump (c.stats.autoNaps);
      port.nap (entry, seen, napTicks);
      const uint64_t after = port.now ();
      ufsIrqBump (c.stats.sleptTicks, after - before);
      if (slept) *slept += after - before;
      return;
    }
  } else if (adaptive && bytes && bytes <= (c.autoBytes ? c.autoBytes : kUfsIrqSmallBytes) && inflight > c.autoInflight) {
    ufsIrqBump (c.stats.autoDeep);
  }
  if (before - started < budget) {
    if (!adaptive || __atomic_add_fetch (&c.spinning, 1U, __ATOMIC_ACQ_REL) <= kUfsIrqSpinners) {
      if (adaptive) ufsIrqBump (c.stats.autoSpins);
      ufsIrqBump (c.stats.polls);
      port.spin ();
      ufsIrqBump (c.stats.spinTicks, port.now () - before);
      if (adaptive) __atomic_sub_fetch (&c.spinning, 1U, __ATOMIC_ACQ_REL);
      return;
    }
    __atomic_sub_fetch (&c.spinning, 1U, __ATOMIC_ACQ_REL);
    ufsIrqBump (c.stats.autoCapped);
  } else if (adaptive && bytes && bytes <= (c.autoBytes ? c.autoBytes : kUfsIrqSmallBytes)) {
    ufsIrqBump (c.stats.autoSleeps);
  }
  uint64_t us = port.micros (before - started) / 2;
  if (us < kUfsIrqNapMinUs) us = kUfsIrqNapMinUs;
  if (us > kUfsIrqNapMaxUs) us = kUfsIrqNapMaxUs;
  ufsIrqBump (c.stats.sleeps);
  const bool woke = port.block (entry, seen, static_cast<uint32_t> (us));
  const uint64_t after = port.now ();
  ufsIrqBump (c.stats.sleptTicks, after - before);
  if (slept) *slept += after - before;
  const uint32_t bit = 1U << entry;
  if (woke) {
    __atomic_store_n (&c.missRun, 0U, __ATOMIC_RELEASE);
    ufsIrqBump (c.stats.wokeIrq);
    const uint64_t stamp = __atomic_load_n (&c.stamp[entry], __ATOMIC_ACQUIRE);
    if ((__atomic_load_n (&c.notified, __ATOMIC_ACQUIRE) & bit) && stamp >= before && after >= stamp) {
      const uint64_t late = after - stamp;
      ufsIrqBump (c.stats.wakeTicks, late);
      uint64_t max = ufsIrqRead (c.stats.wakeMaxTicks);
      while (late > max && !__atomic_compare_exchange_n (&c.stats.wakeMaxTicks, &max, late, false, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) { }
      ufsIrqAverage (c.wakeEwma, late);
    }
    return;
  }
  ufsIrqBump (c.stats.wokeTimeout);
  // A miss: the mode still on, the command finished (its doorbell bit clear and its status written), and the handler never said so.
  if (!ufsIrqOn (c) || (__atomic_load_n (&c.notified, __ATOMIC_ACQUIRE) & bit) || !port.finished (entry)) return;
  ufsIrqBump (c.stats.misses);
  if (__atomic_add_fetch (&c.missRun, 1U, __ATOMIC_ACQ_REL) < kUfsIrqMissLimit) return;
  if (!__atomic_exchange_n (&c.lost, true, __ATOMIC_ACQ_REL)) ufsIrqBump (c.stats.fallbacks);
  port.enable (0);
  __atomic_store_n (&c.on, false, __ATOMIC_RELEASE);
}

// At the start: `command` runs one command to its end; true when the handler acknowledged its completion (at once, or within
// `pauses` calls of `pause`). False: the line does not deliver; the caller disarms.
template <class Command, class Pause>
static bool ufsIrqProve (UfsIrqCore &c, Command &&command, Pause &&pause, unsigned pauses)
{
  const uint64_t before = ufsIrqRead (c.stats.acks);
  if (!command ()) return false;
  for (unsigned i = 0;; ++i) {
    if (ufsIrqRead (c.stats.acks) != before) return true;
    if (i >= pauses) return false;
    pause ();
  }
}

// One line of counters (the sysctl machdep.native_ufs_irq_stats; times in microseconds through `micros`).
template <class Micros>
static int ufsIrqFormat (const UfsIrqCore &c, char *line, size_t size, uint32_t spinUs, uint64_t lineCount, uint64_t lineStrays,
                         Micros &&micros)
{
  const UfsIrqStats &s = c.stats;
  const uint64_t wokeIrq = ufsIrqRead (s.wokeIrq), entries = ufsIrqRead (s.entries), completions = ufsIrqRead (s.completions);
  return snprintf (line, size, "state=%s on=%u spin_us=%u entries=%llu acks=%llu strays=%llu fatal=%llu completions=%llu "
                   "per_irq_x1000=%llu hist0=%llu hist1=%llu hist2=%llu hist3_4=%llu hist5_8=%llu hist9=%llu "
                   "polls=%llu sleeps=%llu slept_us=%llu woke_irq=%llu woke_timeout=%llu misses=%llu fallbacks=%llu "
                   "wake_us=%llu wake_mean_us=%llu wake_max_us=%llu line_count=%llu line_strays=%llu "
                   "auto=%u spun_us=%llu wake_ewma_us=%llu small_ewma_us=%llu auto_spin_polls=%llu auto_sleeps=%llu auto_capped=%llu "
                   "auto_bytes=%u auto_inflight=%u auto_lead_us=%llu auto_naps=%llu auto_deep=%llu auto_alone_bytes=%u alone_ewma_us=%llu "
                   "uic=%llu",
                   ufsIrqStateName (ufsIrqState (c)), ufsIrqOn (c) ? 1U : 0U, spinUs, (unsigned long long) entries,
                   (unsigned long long) ufsIrqRead (s.acks), (unsigned long long) ufsIrqRead (s.strays),
                   (unsigned long long) ufsIrqRead (s.fatal), (unsigned long long) completions,
                   (unsigned long long) (entries ? completions * 1000 / entries : 0),
                   (unsigned long long) ufsIrqRead (s.perEntry[0]), (unsigned long long) ufsIrqRead (s.perEntry[1]),
                   (unsigned long long) ufsIrqRead (s.perEntry[2]), (unsigned long long) ufsIrqRead (s.perEntry[3]),
                   (unsigned long long) ufsIrqRead (s.perEntry[4]), (unsigned long long) ufsIrqRead (s.perEntry[5]),
                   (unsigned long long) ufsIrqRead (s.polls), (unsigned long long) ufsIrqRead (s.sleeps),
                   (unsigned long long) micros (ufsIrqRead (s.sleptTicks)), (unsigned long long) wokeIrq,
                   (unsigned long long) ufsIrqRead (s.wokeTimeout), (unsigned long long) ufsIrqRead (s.misses),
                   (unsigned long long) ufsIrqRead (s.fallbacks), (unsigned long long) micros (ufsIrqRead (s.wakeTicks)),
                   (unsigned long long) (wokeIrq ? micros (ufsIrqRead (s.wakeTicks)) / wokeIrq : 0),
                   (unsigned long long) micros (ufsIrqRead (s.wakeMaxTicks)), (unsigned long long) lineCount,
                   (unsigned long long) lineStrays, __atomic_load_n (&c.autoSpin, __ATOMIC_RELAXED) ? 1U : 0U,
                   (unsigned long long) micros (ufsIrqRead (s.spinTicks)),
                   (unsigned long long) micros (__atomic_load_n (&c.wakeEwma, __ATOMIC_RELAXED)),
                   (unsigned long long) micros (__atomic_load_n (&c.smallEwma, __ATOMIC_RELAXED)),
                   (unsigned long long) ufsIrqRead (s.autoSpins), (unsigned long long) ufsIrqRead (s.autoSleeps),
                   (unsigned long long) ufsIrqRead (s.autoCapped), c.autoBytes, c.autoInflight,
                   (unsigned long long) micros (__atomic_load_n (&c.autoLeadTicks, __ATOMIC_RELAXED)),
                   (unsigned long long) ufsIrqRead (s.autoNaps), (unsigned long long) ufsIrqRead (s.autoDeep), c.autoAloneBytes,
                   (unsigned long long) micros (__atomic_load_n (&c.aloneEwma, __ATOMIC_RELAXED)),
                   (unsigned long long) ufsIrqRead (s.uic));
}
