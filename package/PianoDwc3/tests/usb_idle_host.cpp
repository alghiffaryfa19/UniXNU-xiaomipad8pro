// SPDX-License-Identifier: GPL-2.0-or-later
// Host test of UsbIdle.h: the USB thread's tier and period for every state of the link, and the wake-ups a second each gives.
//   c++ -std=c++20 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=undefined -I.. usb_idle_host.cpp -o /tmp/usb_idle_host && /tmp/usb_idle_host
#include "UsbIdle.h"
#include <cstdio>
#include <initializer_list>

using namespace pianousb;
static int failures;
#define CHECK(c) do { if (!(c)) { std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++failures; } } while (0)

static void recoveryWaits()
{
  UsbRecovery recovery;
  CHECK(!recovery.waitMs(1, true));
  for (unsigned i = 1; i <= 1024; ++i) CHECK(recovery.waitMs(i, false) == UsbRecovery::kRetryMs);
  CHECK(!recovery.attempts());   // clocks off does not spend a reset or schedule a busy pass
  uint64_t now = 1025;
  for (unsigned i = 0; i < UsbRecovery::kTries; ++i) {
    CHECK(!recovery.waitMs(now, true));
    recovery.attempted(now, false);
    CHECK(recovery.waitMs(now, true) == UsbRecovery::kRetryMs);
    if (!recovery.exhausted()) CHECK(recovery.waitMs(now + UsbRecovery::kRetryMs - 1, true) == 1);
    now += UsbRecovery::kRetryMs;
  }
  CHECK(recovery.exhausted() && recovery.waitMs(now, true) == UsbRecovery::kRetryMs);
  recovery.observeLink(0);   // a steady link or a suspend/resume does not rearm a permanent fault
  recovery.observeLink(3);
  recovery.observeLink(0);
  CHECK(recovery.exhausted());
  recovery.observeLink(dwc3::kLinkDisconnected);
  recovery.observeLink(5);
  CHECK(recovery.exhausted());
  recovery.observeLink(0);
  CHECK(!recovery.attempts() && !recovery.waitMs(now, true));
  recovery.attempted(now, false);
  recovery.clear();   // sleep park
  CHECK(!recovery.attempts() && !recovery.waitMs(now, true));
}

int main()
{
  recoveryWaits();
  const UsbActivity quiet{false, false, false, false, false, 0, 60000, 60000};
  // No cable (nothing ever configured, no event): idle, 250 ms polled (4 wake-ups a second instead of ~1000), 1 s with the IRQ.
  CHECK(usbTier(quiet) == UsbTier::idle);
  CHECK(periodMs(usbTier(quiet), kPolledPeriods) == 250 && periodMs(usbTier(quiet), kIrqPeriods) == 1000);
  CHECK(1000 / periodMs(UsbTier::idle, kPolledPeriods) == 4);
  {   // enumeration: events within the last 3 s, not configured yet
    UsbActivity a = quiet;
    a.sinceEventMs = 500;
    CHECK(usbTier(a) == UsbTier::attached);
    a.sinceActivityMs = 150;
    CHECK(usbTier(a) == UsbTier::busy && periodMs(UsbTier::busy, kPolledPeriods) == 1);
    a.sinceActivityMs = 200;
    CHECK(usbTier(a) == UsbTier::attached);
    a.sinceEventMs = 3000;
    CHECK(usbTier(a) == UsbTier::idle);
  }
  {   // configured
    UsbActivity a = quiet;
    a.configured = true;
    CHECK(usbTier(a) == UsbTier::attached && periodMs(UsbTier::attached, kPolledPeriods) == 50);
    a.portOpen = true;
    CHECK(usbTier(a) == UsbTier::open && periodMs(UsbTier::open, kPolledPeriods) == 20 && periodMs(UsbTier::open, kIrqPeriods) == 20);
    a.portOpen = false;
    a.netUp = true;
    CHECK(usbTier(a) == UsbTier::open);
    a.linkState = 3;   // the Mac asleep: suspend
    CHECK(usbTier(a) == UsbTier::idle);
    a.linkState = 0;
    a.ep0Active = true;
    CHECK(usbTier(a) == UsbTier::busy);
    a.ep0Active = false;
    a.txPending = true;
    CHECK(usbTier(a) == UsbTier::busy);
    a.txPending = false;
    a.sinceActivityMs = 0;
    CHECK(usbTier(a) == UsbTier::busy);
  }
  for (const uint32_t state : {3u, 5u}) {
    UsbActivity a{true, true, true, true, true, state, 1, 1};
    CHECK(usbTier(a) == UsbTier::idle);
    a.linkState = 15;   // the host resumes while work is queued
    CHECK(usbTier(a) == UsbTier::busy);
  }
  UsbActivity detached = quiet;
  detached.linkState = 4;
  CHECK(usbTier(detached) == UsbTier::idle);
  detached.sinceActivityMs = 1;
  CHECK(usbTier(detached) == UsbTier::busy);
  CHECK(tierName(UsbTier::idle)[0] == 'i' && tierName(UsbTier::busy)[0] == 'b');
  // The interrupt handler's decision.
  CHECK(dwc3IrqAction(4, 0x1000) == IrqAction::mask);
  CHECK(dwc3IrqAction(4, 0x80001000u) == IrqAction::stray);   // masked and still entered: the mask did not drop the line
  CHECK(dwc3IrqAction(0, 0x1000) == IrqAction::stray);        // nothing pending
  CHECK(dwc3IrqAction(0x10000, 0x1000) == IrqAction::stray);  // only bits 15:0 count
  CoreIrqGate gate;
  CHECK(!gate.enter() && !gate.inFlight());
  gate.enable();
  CHECK(gate.enter() && gate.inFlight() && !gate.enter());
  gate.disable();  // release waits for the old handler and refuses another one
  CHECK(gate.inFlight() && !gate.enter());
  gate.leave();
  CHECK(!gate.inFlight() && !gate.enter());
  if (failures) {
    std::printf("usb_idle_host: %d failure(s)\n", failures);
    return 1;
  }
  std::printf("usb_idle_host: all passed\n");
  return 0;
}
