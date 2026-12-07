// SPDX-License-Identifier: GPL-2.0-or-later
// The controller hand-off between PianoDwc3 (device mode, the debug channel) and PianoUsbHost (host mode), docs/drivers/usb-host.md H3.
// Default off: only with piano-usb-handoff=1 does PianoDwc3 answer the platform function below; without it the controller is
// PianoDwc3's for the whole boot, as before. Shared by both kexts (PianoUsbHost includes it from package/PianoDwc3); no link
// dependency: PianoUsbHost finds the registered PianoDwc3 service by class and calls
//     callPlatformFunction("piano-usb-handoff", false, (void *)ask, (uint32_t *)state, (void *)timeoutMs, nullptr)
// ask: release (PianoDwc3 masks its event interrupt, stops the device controller and retires its transfers, then parks its USB thread;
// the console rings keep filling and are replayed later; only while awake) or reclaim (PianoDwc3 waits out a sleep, re-reads the core's
// power domain and clocks and, only when they read on, runs its whole takeover again: halt, soft reset, device mode, the VBUS/session
// override through its sleep guard, run), or state (which also withdraws a release the worker has yet to claim). It
// returns kIOReturnSuccess with *state once the USB thread has done it (or the state as it is after timeoutMs, at most 5 s),
// kIOReturnUnsupported when the switch is off. The caller (PianoUsbHost) returns the core to device mode (PRTCAPDIR, the override as
// it found it, each glue store behind its clock gate) before it asks for the reclaim. Portable (host-tested by
// package/PianoDwc3/tests/usb_handoff_host.cpp): the decision the USB thread takes between passes.
#pragma once
#include <stdint.h>

namespace pianousb {

constexpr const char *kHandoffFunction = "piano-usb-handoff";
// ReclaimFault additionally permits the shared-domain owner to acknowledge
// latched context faults after the borrower confirms xHCI stopped and reset.
enum HandoffAsk : uint32_t { kAskState = 0, kAskRelease = 1, kAskReclaim = 2, kAskReclaimFault = 3 };
constexpr uint32_t kReleaseInFlight = 4; // private worker token, never a platform request
inline bool handoffIsReclaim(uint32_t ask) { return ask == kAskReclaim || ask == kAskReclaimFault; }
enum HandoffState : uint32_t {
  kHoOff = 0,        // piano-usb-handoff=0: never released
  kHoStarting = 1,   // before (or during) PianoDwc3's takeover: ask again later
  kHoDevice = 2,     // the device controller runs: PianoDwc3's
  kHoReleased = 3,   // stopped and parked: the core is free for PianoUsbHost
  kHoReclaiming = 6, // request accepted; the USB thread owns recovery
  kHoReleasing = 7,  // worker claimed release; cancellation cannot withdraw it
  kHoUnsafe = 5,     // device quiescence unconfirmed: never lend; only a device recovery is permitted
  kHoFailed = 4,     // a takeover failed: idle; not permission for a host to borrow
};
inline const char *handoffStateName(uint32_t s)
{
  switch (s) {
    case kHoOff: return "off (piano-usb-handoff=0)";
    case kHoStarting: return "starting";
    case kHoDevice: return "device (PianoDwc3 runs the controller)";
    case kHoReleased: return "released";
    case kHoReclaiming: return "reclaiming";
    case kHoReleasing: return "releasing (device quiescence pending)";
    case kHoUnsafe: return "unsafe (device quiescence unconfirmed)";
    case kHoFailed: return "failed (PianoDwc3 idle)";
    default: return "?";
  }
}

inline bool handoffReplaceAsk(volatile uint32_t &pending, uint32_t expected, uint32_t next)
{
  return __atomic_compare_exchange_n(&pending, &expected, next, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
}

inline uint32_t handoffReportedState(const volatile uint32_t &pending, const volatile uint32_t &state)
{
  const uint32_t ask = __atomic_load_n(&pending, __ATOMIC_ACQUIRE);
  const uint32_t current = __atomic_load_n(&state, __ATOMIC_ACQUIRE);
  return ask == kReleaseInFlight && current == kHoDevice ? uint32_t(kHoReleasing) : current;
}

// What the USB thread does with the pending ask in its state: release only a running device controller, reclaim only a released (or
// failed) one; anything else leaves it as it is (the caller reads the state back).
enum class HandoffDo : uint8_t { nothing, release, reclaim };
inline HandoffDo handoffDecide(uint32_t state, uint32_t ask)
{
  if (ask == kAskRelease && state == kHoDevice) return HandoffDo::release;
  if (ask == kAskReclaimFault && (state == kHoReleased || state == kHoReclaiming)) return HandoffDo::reclaim;
  if (ask == kAskReclaim && (state == kHoReleased || state == kHoFailed || state == kHoUnsafe || state == kHoReclaiming)) return HandoffDo::reclaim;
  return HandoffDo::nothing;
}
inline bool handoffClaimReclaim(volatile uint32_t &state, uint32_t expected, uint32_t ask)
{
  return expected != kHoReclaiming && handoffDecide(expected, ask) == HandoffDo::reclaim &&
         __atomic_compare_exchange_n(&state, &expected, uint32_t(kHoReclaiming), false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
}
// The state the caller waits for after an ask (the USB thread got to it): release -> released or failed, reclaim -> device or failed.
inline bool handoffSettled(uint32_t ask, uint32_t state)
{
  if (ask == kAskRelease) return state == kHoReleased || state == kHoFailed || state == kHoUnsafe || state == kHoOff;
  if (handoffIsReclaim(ask)) return state == kHoDevice || state == kHoFailed || state == kHoOff;
  return true;
}
// The caller's view: may the core be switched to host now? (PianoDwc3 absent: yes; present: confirmed released only.)
inline bool handoffCoreFree(bool present, uint32_t state) { return !present || state == kHoReleased; }

}  // namespace pianousb
