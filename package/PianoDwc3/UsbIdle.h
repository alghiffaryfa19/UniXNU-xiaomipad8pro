// SPDX-License-Identifier: GPL-2.0-or-later
// The USB thread's wait between passes (docs/power-irq.md). The loop used to sleep 1 ms after every pass without events, forever:
// about 1000 wake-ups a second with no cable at all. Now the wait follows the link: 1 ms only while something moves (and 200 ms
// after), 20 ms with a port open (the kernel-log pump), 50 ms configured without an open port, 250 ms with no host (nothing
// configured and no event for 3 s, or the link in suspend). With the core's interrupt (piano-usb-irq=1: SPI 133) and the producers'
// kicks ending a wait early, the periods only bound the bookkeeping (EP0 watchdog, log pump, DSTS report): 10/20/200/1000 ms.
// Portable (tests/usb_idle_host.cpp).
#pragma once
#include "Dwc3Regs.h"

namespace pianousb {

enum class UsbTier : uint8_t { busy, open, attached, idle };
constexpr const char *tierName(UsbTier t)
{
  return t == UsbTier::busy ? "busy" : t == UsbTier::open ? "open" : t == UsbTier::attached ? "attached" : "idle";
}

// One pass's view of the link.
struct UsbActivity {
  bool configured;            // SET_CONFIGURATION 1
  bool portOpen;              // a port's DTR set (console, pipe, input port)
  bool netUp;                 // the NCM data interface selected
  bool ep0Active;             // a control transfer in its data or status stage
  bool txPending;             // bytes waiting for an open port whose IN endpoint is free
  uint32_t linkState;         // DSTS.USBLNKST
  uint64_t sinceActivityMs;   // since the last pass that saw an event, moved log bytes or was kicked
  uint64_t sinceEventMs;      // since the last pass that saw an event (or the thread's start)
};

struct UsbPeriods {
  uint32_t busy, open, attached, idle;
};
constexpr UsbPeriods kPolledPeriods{1, 20, 50, 250};
constexpr UsbPeriods kIrqPeriods{10, 20, 200, 1000};
constexpr uint32_t kBusyHoldMs = 200, kQuietMs = 3000;

constexpr UsbTier usbTier(const UsbActivity &a)
{
  // Pending EP0/IN work cannot make progress until the host resumes.
  if (dwc3::linkSuspended(a.linkState)) return UsbTier::idle;
  if (a.ep0Active || a.txPending || a.sinceActivityMs < kBusyHoldMs) return UsbTier::busy;
  if (a.linkState == dwc3::kLinkDisconnected || (!a.configured && a.sinceEventMs >= kQuietMs)) return UsbTier::idle;
  if (a.configured && (a.portOpen || a.netUp)) return UsbTier::open;
  return UsbTier::attached;
}

constexpr uint32_t periodMs(UsbTier t, const UsbPeriods &p)
{
  return t == UsbTier::busy ? p.busy : t == UsbTier::open ? p.open : t == UsbTier::attached ? p.attached : p.idle;
}

// Once the reset budget is spent, a new session rearms it after an observed
// disconnect and reconnect, or when the worker parks for system sleep.
class UsbRecovery {
 public:
  static constexpr unsigned kTries = 3;
  static constexpr uint32_t kRetryMs = 1000;

  void clear() { *this = {}; }
  unsigned attempts() const { return attempts_; }
  bool exhausted() const { return attempts_ >= kTries; }

  void attempted(uint64_t nowMs, bool ok)
  {
    ++attempts_;
    retryAtMs_ = ok ? 0 : nowMs + kRetryMs;
  }

  void observeLink(uint32_t state)
  {
    if (!exhausted()) return;
    if (state == dwc3::kLinkDisconnected) detached_ = true;
    if (detached_ && state == 0) clear();
  }

  uint32_t waitMs(uint64_t nowMs, bool clocked) const
  {
    if (!clocked || exhausted()) return kRetryMs;
    return nowMs < retryAtMs_ ? uint32_t(retryAtMs_ - nowMs) : 0;
  }

 private:
  uint64_t retryAtMs_ = 0;
  unsigned attempts_ = 0;
  bool detached_ = false;
};

// The core interrupt's primary handler (piano-usb-irq=1): events pending (GEVNTCOUNT) with the interrupt unmasked -> mask it
// (GEVNTSIZ bit 31: the level line drops) and wake the thread, which unmasks after it has taken the events; anything else is an
// entry with nothing to deassert, for the storm guard.
enum class IrqAction : uint8_t { mask, stray };
constexpr IrqAction dwc3IrqAction(uint32_t gevntcount, uint32_t gevntsiz)
{
  return (gevntcount & 0xffffu) && !(gevntsiz & (1u << 31)) ? IrqAction::mask : IrqAction::stray;
}

// The SPI registration survives a role loan. Claim MMIO access before
// reading the core, and close admission before the USB worker lends it.
class CoreIrqGate {
public:
  void enable() { __atomic_store_n(&state, enabled, __ATOMIC_RELEASE); }
  bool enter()
  {
    uint32_t expected = enabled;
    return __atomic_compare_exchange_n(&state, &expected, enabled | active, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
  }
  void leave() { __atomic_fetch_and(&state, ~active, __ATOMIC_RELEASE); }
  void disable() { __atomic_fetch_and(&state, ~enabled, __ATOMIC_ACQ_REL); }
  bool inFlight() const { return __atomic_load_n(&state, __ATOMIC_ACQUIRE) & active; }

private:
  static constexpr uint32_t enabled = 1, active = 2;
  uint32_t state = 0;
};

}  // namespace pianousb
