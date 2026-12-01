// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
// X6 (2026-12-02, docs/drivers/sleep-wake-audit.md, docs/power.md §4): PianoDp's power-tree sleep model. The power thread's
// setPowerState(kOff) refuses live admissions at once (the worker reads the flag on every pass and closes a route with its own
// ladder, the same path the C0 sleep gate already drives), wakes the worker and waits bounded for the closed confirmation; an
// unconfirmed quiesce must not freeze a live DP route, so the suspend is cancelled instead (pianopower::cancelSystemSleep,
// piano-sleep-cancel=1). No MMIO runs in the power callback: the DP AUX/PHY blocks may already be clock-gated by another
// driver's kOff. C0 (dpSleepBlocked in PianoDp.cpp) still refuses a live admission on any boot where a suspend can actually
// happen, so the quiesce below normally has nothing to close.
namespace pianodp {

struct SleepGate {
  // Power thread: asleep (setPowerState saw the suspend); worker: quiesced (nothing DP is up). Both read with the
  // __atomic_* builtins from either thread; one writer per field at a time (the power thread flips asleep, the worker
  // confirms quiesced).
  bool asleep = false;
  bool quiesced = true;

  void suspend()
  {
    __atomic_store_n(&asleep, true, __ATOMIC_SEQ_CST);
    __atomic_store_n(&quiesced, false, __ATOMIC_RELEASE);
  }
  // setPowerState(kOn) (also after a cancelled suspend, whose drivers all see kOn at once): the ladder re-admits on its next pass.
  void resume()
  {
    __atomic_store_n(&asleep, false, __ATOMIC_RELEASE);
    __atomic_store_n(&quiesced, true, __ATOMIC_RELEASE);
  }
  // The worker, every pass: the live path is blocked while asleep; confirm only when the route and the stream are down and no
  // restore is still pending (live: an active aux route or stream work; pending: a retry ladder that may still touch the PHY).
  bool blockLive() const { return __atomic_load_n(&asleep, __ATOMIC_ACQUIRE); }
  void confirm(bool live, bool pending)
  {
    if (__atomic_load_n(&asleep, __ATOMIC_ACQUIRE))
      __atomic_store_n(&quiesced, !live && !pending, __ATOMIC_RELEASE);
  }
  // The power thread's bounded wait: an unconfirmed quiesce may not freeze a live DP route.
  bool mayFreeze() const { return !blockLive() || __atomic_load_n(&quiesced, __ATOMIC_ACQUIRE); }
};

}  // namespace pianodp
