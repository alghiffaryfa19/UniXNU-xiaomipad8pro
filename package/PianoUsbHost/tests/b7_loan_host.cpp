// SPDX-License-Identifier: GPL-2.0-or-later
// c++ -std=c++20 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -I.. -I../../PianoDwc3 b7_loan_host.cpp -o /tmp/b7_loan_host && /tmp/b7_loan_host
#include "ControllerLoan.h"
#include "Eusb2Repeater.h"
#include "NubIrqGate.h"
#include "PortRole.h"
#include "UsbHandoff.h"
#include <array>
#include <cassert>
#include <cstdio>
#include <vector>

using namespace pianousbhost;
using namespace pianoucsi;

struct ActiveEndpoints {
  NubIrqGate irq{};
  uint64_t now = 0;
  unsigned commands = 2, pending = 0, completed = 0, erdp = 0, resets = 0, reclaims = 0;
  bool timeout = false, wedged = false, drainFailed = false, terminated = false, drainBeforeTerminate = false;

  ActiveEndpoints() { assert(irq.enable([] {})); }

  // Apple submits Stop Endpoint, waits for its completion, then submits Disable Slot.
  // Both doorbells are rung by terminate(), after the manager began teardown.
  bool terminate(unsigned budget)
  {
    assert(!pending);
    drainBeforeTerminate = irq.quiescing();
    const uint64_t end = now + budget;
    for (unsigned command = 0; command < commands; ++command) {
      ++pending;
      while (pending && now < end) {
        ++now;
        if (irq.enter() && !wedged) {
          ++completed;
          erdp += 16;
          --pending;
        }
        irq.leave();
      }
      if (pending) {
        timeout = true;
        return false;
      }
    }
    terminated = true;
    return true;
  }

  AppleDownResult down(bool v2)
  {
    const auto drain = [&] {
      if (drainFailed) irq.enter();
      return irq.teardownDrain([] {}, [&] { return now; }, [&] { ++now; }, 10);
    };
    const auto result = appleDownOrder(v2, drain, [&](unsigned budget) { return terminate(budget); });
    if (result == AppleDownResult::stopped) {
      assert(terminated && !pending && irq.quiescing() && !irq.inFlight);
      ++resets;
      ++reclaims;
    }
    if (drainFailed) irq.leave();
    return result;
  }
};

static void testActiveEndpoints()
{
  ActiveEndpoints emptyPort;
  emptyPort.commands = 0;
  assert(emptyPort.down(false) == AppleDownResult::stopped);
  assert(emptyPort.drainBeforeTerminate && !emptyPort.erdp && emptyPort.reclaims == 1);

  ActiveEndpoints legacy;
  assert(legacy.down(false) == AppleDownResult::terminationUnconfirmed);
  assert(legacy.drainBeforeTerminate && legacy.timeout && legacy.now == 5000 && legacy.pending == 1);
  assert(!legacy.completed && !legacy.erdp && !legacy.resets && !legacy.reclaims);
  assert(legacy.irq.quiescing() && !legacy.irq.enable([] {}));

  ActiveEndpoints v2;
  assert(v2.down(true) == AppleDownResult::stopped);
  assert(!v2.drainBeforeTerminate && !v2.timeout && !v2.pending && v2.now == 2 && v2.completed == 2 && v2.erdp == 32);
  assert(v2.resets == 1 && v2.reclaims == 1 && !v2.irq.enable([] {}));

  ActiveEndpoints wedged;
  wedged.wedged = true;
  assert(wedged.down(true) == AppleDownResult::terminationUnconfirmed);
  assert(wedged.now == 2000 && wedged.timeout && wedged.pending == 1 && !wedged.irq.quiescing());
  assert(!wedged.resets && !wedged.reclaims);
  assert(wedged.irq.enter());  // late Stop Endpoint can still complete while held
  wedged.irq.leave();

  for (bool v2Mode : {false, true}) {
    ActiveEndpoints undrained;
    undrained.drainFailed = true;
    assert(undrained.down(v2Mode) == AppleDownResult::drainUnconfirmed);
    assert(undrained.terminated == v2Mode && !undrained.timeout && undrained.irq.quiescing());
    assert(!undrained.resets && !undrained.reclaims);
  }
}

static std::array<uint8_t, 33> panFrame(uint8_t orientation = 0, uint8_t mux = kMuxUsb3)
{
  std::array<uint8_t, 33> frame{};
  put32(frame.data(), kOwnerPort);
  put32(frame.data() + 4, kTypeRequest);
  put32(frame.data() + 8, kOpPortNotify);
  frame[13] = orientation;
  frame[14] = mux;
  return frame;
}

static void testStrictGate()
{
  PianoUsbcObservation status{};
  status.version = PIANO_USBC_OBSERVATION_VERSION;
  status.owned = status.ready = status.valid = 1;
  status.connector = 1;
  status.generation = 5;
  status.updated_ms = 20;
  status.expires_ms = 200;
  status.ucsi_version = kV1_2;
  status.status_bytes = 9;
  status.status[2] = kModeDefault | (1u << 3) | (1u << 4) | (kPartnerFlagUsb << 5);
  status.status[3] = kPartnerUfp << 5;
  PortWitnesses w;
  w.gpioRead = true;
  assert(observePort(w, status, 20));
  assert(!observedHostPowerReady(status, 20));
  status.host_flags = PIANO_USBC_HOST_OWN_BUS_GUARD;
  assert(!observedHostPowerReady(status, 20));
  status.host_flags = PIANO_USBC_HOST_BOARD_ACKED;
  assert(!observedHostPowerReady(status, 20));
  status.host_flags |= PIANO_USBC_HOST_OWN_BUS_GUARD;
  assert(observedHostPowerReady(status, 20));
  assert(!observedHostPowerReady(status, 19) && !observedHostPowerReady(status, 201));
  auto unbound = status;
  unbound.generation = 0;
  assert(!observedHostPowerReady(unbound, 20));
  status.version--;
  assert(!observedHostPowerReady(status, 20));

  const auto frame = panFrame();
  const auto pan = receivePan(frame.data(), 32, 5, 10);
  HostRoute original, later;
  assert(strictHostGate(true, w, false, pan, 5, 20, 1, &original));
  assert(strictHostGate(true, w, false, pan, 5, 21, 1, &later) && original.matches(later));
  assert(!strictHostGate(false, w, false, pan, 5, 20, 1));
  assert(!strictHostGate(true, w, false, pan, 6, 20, 1));  // previous owner generation
  assert(!strictHostGate(true, w, false, pan, 5, 20, 11)); // previous attachment
  assert(!strictHostGate(true, w, false, pan, 5, 9, 0));   // future timestamp
  assert(strictHostGate(true, w, false, pan, 5, 9 + kPanFreshMs, 0));
  assert(!strictHostGate(true, w, false, pan, 5, 10 + kPanFreshMs, 0));
  assert(strictHostGate(true, w, false, pan, 5, 10 + kPanFreshMs, 0, &later, true) && original.matches(later));
  assert(!strictHostGate(true, w, false, pan, 6, 10 + kPanFreshMs, 0, &later, true));
  for (unsigned length : {0u, 14u, 15u, 31u, 33u}) {
    assert(!strictHostGate(true, w, false, receivePan(frame.data(), length, 5, 10), 5, 20, 0));
  }
  auto invalid = frame;
  put32(invalid.data() + 4, 2);
  assert(!receivePan(invalid.data(), 32, 5, 10).port.full);
  invalid = frame;
  invalid[12] = 1;
  assert(!receivePan(invalid.data(), 32, 5, 10).port.full);
  invalid = frame;
  put32(invalid.data() + 8, kOpNotify);
  assert(!receivePan(invalid.data(), 32, 5, 10).port.full);

  for (uint8_t mux : {uint8_t(kMuxTunnel), uint8_t(kMuxNone), uint8_t(0xff)}) {
    const auto changed = panFrame(0, mux);
    assert(!strictHostGate(true, w, false, receivePan(changed.data(), 32, 5, 11), 5, 20, 0));
  }
  // C0 (G5, G6): DP 4 lanes (pin C/E) removes only the SS lanes, so the UTMI host is admitted, and a dock entering DP after the
  // USB start (mux 1 -> 2 or 3) is a plan update: the live route still matches.
  for (uint8_t mux : {uint8_t(kMuxDp4), uint8_t(kMuxUsb3Dp)}) {
    const auto dpMux = panFrame(0, mux);
    assert(strictHostGate(true, w, false, receivePan(dpMux.data(), 32, 5, 11), 5, 20, 0, &later));
    assert(later.mux == mux && original.matches(later));
  }
  // The connector epoch is part of the route: a committed detach or partner change between admission and now ends the loan.
  assert(strictHostGate(true, w, false, pan, 5, 20, 1, &later, false, false, 7) && !original.matches(later));
  HostRoute epochA, epochB;
  assert(strictHostGate(true, w, false, pan, 5, 20, 1, &epochA, false, false, 7));
  assert(strictHostGate(true, w, false, pan, 5, 21, 1, &epochB, true, false, 7) && epochA.matches(epochB));
  // G7: a PAN the arbiter committed to the current epoch admits a host however old it is (a dock plugged long before host=1).
  assert(!strictHostGate(true, w, false, pan, 5, 10 + 10 * kPanFreshMs, 0));
  assert(strictHostGate(true, w, false, pan, 5, 10 + 10 * kPanFreshMs, 0, &later, false, true, 7) && later.epoch == 7);
  assert(!strictHostGate(true, w, false, pan, 6, 10 + 10 * kPanFreshMs, 0, &later, false, true, 7));   // still its generation
  assert(!strictHostGate(true, w, false, pan, 5, 10 + 10 * kPanFreshMs, 11, &later, false, true, 7));  // still after the detach
  {
    PianoUsbcPlan plan{};
    plan.version = PIANO_USBC_PLAN_VERSION;
    plan.valid = plan.pan = plan.connected = 1;
    plan.generation = 5;
    plan.mux = kMuxUsb3;
    plan.orientation = 0;
    assert(planCommitsPan(plan, pan, 5));
    assert(!planCommitsPan(plan, pan, 6));
    plan.mux = kMuxDp4;
    assert(!planCommitsPan(plan, pan, 5));   // the plan holds a newer PAN than this witness
    plan.mux = kMuxUsb3;
    plan.orientation = 1;
    assert(!planCommitsPan(plan, pan, 5));
    plan.orientation = 0;
    plan.valid = 0;
    assert(!planCommitsPan(plan, pan, 5));
    plan.valid = 1;
    plan.version = 3;
    assert(!planCommitsPan(plan, pan, 5));
  }
  assert(hostMuxAllowed(kMuxUsb3) && hostMuxAllowed(kMuxDp4) && hostMuxAllowed(kMuxUsb3Dp));
  assert(!hostMuxAllowed(kMuxNone) && !hostMuxAllowed(kMuxTunnel));
  assert(!strictHostGate(true, w, false, {}, 5, 20, 0)); // PAN lost/replaced during release
  const auto reversed = panFrame(1);
  const auto reversePan = receivePan(reversed.data(), 32, 5, 10);
  assert(!strictHostGate(true, w, false, reversePan, 5, 20, 0));
  w.gpioHigh = true;
  assert(strictHostGate(true, w, false, reversePan, 5, 20, 0, &later));
  assert(later.orientation == 2 && original.orientation == 1 && !original.matches(later));
  w.ucsi.orientation = 0;
  assert(!strictHostGate(true, w, false, reversePan, 5, 20, 0)); // UCSI 2.x disagrees
  w.ucsi.orientation = -1;
  w.gpioRead = false;
  assert(!strictHostGate(true, w, false, reversePan, 5, 20, 0)); // missing independent witness
  w.gpioRead = true;
  w.gpioHigh = false;
  const auto unknown = panFrame(0xff);
  assert(!strictHostGate(true, w, false, receivePan(unknown.data(), 32, 5, 10), 5, 20, 0));
  w.ucsi.partnerType = kPartnerAudio;
  assert(!strictHostGate(true, w, false, pan, 5, 20, 0));
  w.ucsi.partnerType = kPartnerCableUfp;
  w.ucsi.provider = false;
  assert(!strictHostGate(true, w, false, pan, 5, 20, 0));
  assert(strictHostGate(true, w, true, pan, 5, 20, 0, &later));
  assert(!original.matches(later));
  w.ucsi.partnerFlags = kPartnerFlagAltMode;
  assert(!strictHostGate(true, w, true, pan, 5, 20, 0));
  assert(hostGate(true, portView(w), true)); // legacy admits this witness

  // The strict gate's no-PAN branch (USBHOST-GATE.md §5): this firmware sends PANs only on altmode events, so a plain non-PD OTG
  // UFP gets none at all; the arbiter's committed plan admits USB2HOST for the connector epoch instead (machdep.piano_usbc.nopan,
  // the kext's default). Without a plan the branch is closed, exactly as before.
  assert(!strictHostGate(true, w, false, {}, 5, 20, 0, &later, false, false, 7, true));
  assert(!strictHostGate(true, w, false, {}, 5, 20, 0));  // the default keeps the old behaviour (nopan off)
  {
    w.ucsi.partnerType = kPartnerUfp;
    w.ucsi.provider = true;      // the OTG adapter: we source VBUS
    w.ucsi.partnerFlags = 0;     // the firmware's flags byte is unreliable (§2): the partner type itself is the data witness
    PianoUsbcPlan plan{};
    plan.version = PIANO_USBC_PLAN_VERSION;
    plan.valid = plan.connected = 1;
    plan.generation = 5;
    plan.epoch = 7;
    plan.partner = kPartnerUfp;
    plan.power = 1;
    plan.admitted = PIANO_USBC_FN_USB2HOST;
    HostRoute loaned, again;
    bool noPan = false;
    assert(strictHostGate(true, w, false, {}, 5, 20, 0, &loaned, false, false, 7, true, &plan, &noPan));
    assert(noPan && loaned.epoch == 7 && loaned.mux == 0 && loaned.orientation == 1 && loaned.vbus == 1);
    assert(strictHostGate(true, w, false, {}, 5, 21, 0, &again, true, false, 7, true, &plan, &noPan) && loaned.matches(again));
    // A committed detach, partner or power change bumps the epoch: the loan's route stops matching and the loan ends at once.
    plan.epoch = 8;
    assert(strictHostGate(true, w, false, {}, 5, 20, 0, &again, false, false, 8, true, &plan, &noPan) && !loaned.matches(again));
    plan.connected = 0;
    plan.admitted = 0;
    assert(!strictHostGate(true, w, false, {}, 5, 20, 0, &again, false, false, 8, true, &plan));  // the detach itself closes
    plan.connected = 1;
    // A DFP (the Mac console cable) never passes: the plan admits nothing for it, and even with the bit forced the role
    // decision keeps a DFP partner in device mode.
    plan.partner = kPartnerDfp;
    assert(!strictHostGate(true, w, false, {}, 5, 20, 0, &again, false, false, 8, true, &plan));
    plan.partner = kPartnerUfp;
    plan.admitted = PIANO_USBC_FN_USB2HOST;   // forced: only the role decision may refuse a DFP now
    w.ucsi.partnerType = kPartnerDfp;
    assert(!strictHostGate(true, w, false, {}, 5, 20, 0, &again, false, false, 8, true, &plan));
    w.ucsi.partnerType = kPartnerUfp;
    plan.partner = kPartnerUfp;
    w.ucsi.partnerType = kPartnerDfp;
    assert(!strictHostGate(true, w, false, {}, 5, 20, 0, &again, false, false, 8, true, &plan));
    w.ucsi.partnerType = kPartnerUfp;
    // Scoping: a stale plan, a stale caller epoch, an epoch that saw a PAN, no USB2HOST admission (e.g. a USB3 route holding the
    // PIPE), no data witness, no gpio61, a witness disagreement and the switch off each close.
    plan.generation = 6;
    assert(!strictHostGate(true, w, false, {}, 5, 20, 0, &again, false, false, 8, true, &plan));
    plan.generation = 5;
    plan.version = PIANO_USBC_PLAN_VERSION - 1;
    assert(!strictHostGate(true, w, false, {}, 5, 20, 0, &again, false, false, 8, true, &plan));
    plan.version = PIANO_USBC_PLAN_VERSION;
    assert(!strictHostGate(true, w, false, {}, 5, 20, 0, &again, false, false, 7, true, &plan));  // the caller's epoch is stale
    plan.pan = 1;
    assert(!strictHostGate(true, w, false, {}, 5, 20, 0, &again, false, false, 8, true, &plan));  // this epoch saw a PAN
    plan.pan = 0;
    plan.admitted = PIANO_USBC_FN_DP;
    assert(!strictHostGate(true, w, false, {}, 5, 20, 0, &again, false, false, 8, true, &plan));
    plan.admitted = PIANO_USBC_FN_USB2HOST;
    plan.usb_partner = 0;
    plan.partner = kPartnerCable;
    assert(!strictHostGate(true, w, false, {}, 5, 20, 0, &again, false, false, 8, true, &plan));  // a powered cable alone: no data
    plan.partner = kPartnerUfp;
    noPan = false;
    assert(strictHostGate(true, w, false, {}, 5, 20, 0, &again, false, false, 8, true, &plan, &noPan) && noPan);
    plan.usb_partner = 1;
    assert(!strictHostGate(true, w, false, {}, 5, 20, 0, &again, false, false, 8, false, &plan)); // machdep.piano_usbc.nopan=0
    w.gpioRead = false;
    assert(!strictHostGate(true, w, false, {}, 5, 20, 0, &again, false, false, 8, true, &plan));  // no independent orientation
    w.gpioRead = true;
    w.gpioHigh = true;
    w.ucsiVersion = kV2_0;
    w.ucsi.orientation = 0;      // UCSI 2.x says normal, gpio61 says reverse
    assert(!strictHostGate(true, w, false, {}, 5, 20, 0, &again, false, false, 8, true, &plan));
    w.ucsi.orientation = 1;
    assert(strictHostGate(true, w, false, {}, 5, 20, 0, &again, false, false, 8, true, &plan) && again.orientation == 2);
    w.ucsiVersion = kV1_2;
    w.ucsi.orientation = -1;
    w.gpioHigh = false;
    // The powered cable + UFP partner type admits too (tonight's OTG adapter reports partner 4), with the USB flag clear.
    w.ucsi.partnerType = kPartnerCableUfp;
    plan.partner = kPartnerCableUfp;
    plan.usb_partner = 0;
    noPan = false;
    assert(strictHostGate(true, w, false, {}, 5, 20, 0, &again, false, false, 8, true, &plan, &noPan) && noPan);
  }
}

static void testFaultReturn()
{
  using namespace pianousb;
  assert(portOvercurrentBits(kPortOcc | kPortCcs) == kPortOcc);
  assert(portOvercurrentBits(kPortOca | kPortPp) == kPortOca);
  assert(!portOvercurrentBits(~0u));
  for (const auto input : {LoanFaults{kPortOca, 0}, LoanFaults{kPortOcc, 0},
                           LoanFaults{0, 0x40000402, true}}) {
    ControllerLoan loan;
    assert(loan.begin(0, 1000, false));
    loan.started();
    assert(loan.end(200, true, true, true, true, false, true, {kPortCcs, 0x400}) == LoanEnd::none);
    assert(loan.end(201, true, true, true, true, false, false, input) == LoanEnd::none);
    const auto end = loan.end(201, true, true, true, true, false, true, input);
    assert(end == (input.portsc ? LoanEnd::overcurrent : LoanEnd::smmuFault));
    assert(loan.returning());
    const bool stopped = true; // quiescence and host reset confirmed
    assert(handoffDecide(kHoReleased, kAskReclaimFault) == HandoffDo::reclaim);
    assert(handoffDecide(kHoUnsafe, kAskReclaimFault) == HandoffDo::nothing);
    assert(handoffDecide(kHoDevice, kAskReclaimFault) == HandoffDo::nothing);
    uint32_t fsr = input.fsr;
    bool resumed = false;
    constexpr uint32_t cb = 0x80000;
    clearSmmuContextFault(cb, fsr, [&](uint32_t offset, uint32_t value) {
      assert(stopped);
      if (offset == cb + kCbFsr) {
        assert(value == 0x40000002);
        fsr &= ~value; // W1C
      } else {
        assert(offset == cb + 8 && value == 1);
        resumed = true;
      }
    });
    assert((fsr & kFsrFaults) == 0 && fsr == (input.fsr & 0x400) && resumed == (input.fsr != 0));
    const bool reclaimed = handoffSettled(kAskReclaimFault, kHoDevice);
    loan.returned(stopped, true, reclaimed);
    assert(loan.phase == LoanPhase::device && !loan.canBegin());
    loan.disconnected();
    assert(loan.canBegin());
  }
  ControllerLoan diagnostic;
  assert(diagnostic.begin(0, 1000, true));
  diagnostic.started();
  assert(diagnostic.end(10, false, false, false, false) == LoanEnd::none);
  assert(diagnostic.end(10, false, false, false, false, false, true) == LoanEnd::relay);
  assert(diagnostic.end(10, true, true, false, false, false, true) == LoanEnd::role);
  assert(diagnostic.end(10, true, true, true, false, false, true, {0, 0, true}) == LoanEnd::failure);
  assert(diagnostic.end(1000, false, false, false, false) == LoanEnd::timeout);
}

struct RepeaterBus {
  std::array<uint8_t, 256> regs{};
  std::vector<uint8_t> writes;
  unsigned calls = 0, failAt = 0;
  bool writeOnNack = false, ignoreEnableWrite = false, inaccessible = false;

  RepeaterBus()
  {
    regs[kRepForceEn5] = 0x23;
    regs[kRepForceVal5] = 0x95;
  }
  bool read(uint8_t reg, uint8_t &value)
  {
    if (++calls == failAt || inaccessible) return false;
    value = regs[reg];
    return true;
  }
  bool write(uint8_t reg, uint8_t value)
  {
    writes.push_back(reg);
    const bool ok = ++calls != failAt && !inaccessible;
    if ((ok || writeOnNack) && !(ignoreEnableWrite && reg == kRepForceEn5)) regs[reg] = value;
    return ok;
  }
};

static void testRepeater()
{
  RepeaterBus bus;
  Eusb2Repeater repeater;
  const auto before = bus.regs;
  assert(repeater.enter(false, bus) && repeater.restore(bus));
  assert(!bus.calls && !repeater.pending() && bus.regs == before);

  assert(repeater.enter(true, bus));
  assert(!repeater.enter(true, bus)); // no second snapshot during a loan
  assert(repeater.pending() && bus.calls == 6);
  assert(bus.regs[kRepForceEn5] == uint8_t(before[kRepForceEn5] | kRepForce19p2));
  assert(bus.regs[kRepForceVal5] == uint8_t(before[kRepForceVal5] | kRepForce19p2));
  assert(repeater.restore(bus) && !repeater.pending() && bus.regs == before);
  assert((bus.writes == std::vector<uint8_t>{kRepForceVal5, kRepForceEn5, kRepForceEn5, kRepForceVal5}));

  for (unsigned fail = 1; fail <= 6; ++fail) {
    for (bool applied : {false, true}) {
      RepeaterBus nack;
      nack.failAt = fail;
      nack.writeOnNack = applied;
      assert(!repeater.enter(true, nack) && !repeater.pending() && nack.regs == before);
      if (fail <= 2) assert(nack.writes.empty());
    }
  }
  RepeaterBus ignored;
  ignored.ignoreEnableWrite = true;
  assert(!repeater.enter(true, ignored) && !repeater.pending() && ignored.regs == before);
  for (unsigned fail = 7; fail <= 12; ++fail) {
    RepeaterBus nack;
    nack.failAt = fail;
    assert(repeater.enter(true, nack));
    assert(!repeater.restore(nack) && repeater.pending());
    assert(repeater.restore(nack) && !repeater.pending() && nack.regs == before);
  }
  RepeaterBus saved;
  saved.regs[kRepForceEn5] |= kRepForce19p2;
  assert(repeater.enter(true, saved));
  saved.regs[kRepForceVal5] ^= 1u; // retain an unrelated change
  saved.inaccessible = true;
  assert(!repeater.restore(saved) && repeater.pending());
  saved.inaccessible = false;
  assert(repeater.restore(saved) && !repeater.pending());
  assert(saved.regs[kRepForceEn5] == uint8_t(before[kRepForceEn5] | kRepForce19p2));
  assert(saved.regs[kRepForceVal5] == (before[kRepForceVal5] ^ 1u));
}

static void testStorageAndSleep()
{
  ControllerLoan loan;
  assert(loan.begin(1, 100, false));
  loan.started();
  assert(loan.end(101, true, true, true, true) == LoanEnd::timeout);
  assert(loanMustDefer(LoanEnd::timeout, true));
  assert(loanMustDefer(LoanEnd::release, true));
  assert(loanMustDefer(LoanEnd::suspend, true));
  assert(!loanMustDefer(LoanEnd::suspend, false));
  assert(!loanMustDefer(LoanEnd::role, true));
  assert(!loanMustDefer(LoanEnd::unplug, true));
  assert(loan.end(102, true, false, false, true, false, true, {}, LoanEnd::suspend) == LoanEnd::unplug);
  const LoanFaults fault = {kPortOvercurrent, 0, false};
  assert(loan.end(102, true, true, true, true, false, true, fault, LoanEnd::release) == LoanEnd::overcurrent);
  assert(loan.end(102, true, true, true, true, false, true, {}, LoanEnd::suspend) == LoanEnd::suspend);
  assert(loan.returning());
  loan.deferReturn();
  assert(loan.phase == LoanPhase::host && loan.deadline == 101 && loan.returning());
  loan.parked(true);
  loan.disconnected();
  assert(loan.phase == LoanPhase::parked && !loan.canBegin());
  loan.returned(true, true, true);
  assert(loan.phase == LoanPhase::device && !loan.canBegin());
  loan.disconnected();
  assert(loan.canBegin());
  assert(loan.begin(200, 100, false) && loan.returning());
  loan.parked(false);
  loan.disconnected();
  assert(loan.phase == LoanPhase::held && !loan.canBegin());
}

// G3 (P7): a reverse-VBUS source loan holds its ticket only while PianoPower publishes the charging-settled flag,
// and a Mac (DFP) plugged at boot stays in device mode with no source loan at all.
static void testSourceSettleAndDfp()
{
  PianoUsbcObservation status{};
  status.version = PIANO_USBC_OBSERVATION_VERSION;
  status.owned = status.ready = status.valid = 1;
  status.connector = 1;
  status.generation = 5;
  status.updated_ms = 20;
  status.expires_ms = 200;
  status.ucsi_version = kV1_2;
  status.status_bytes = 9;
  assert(!sourcePowerSettled(status, 20));                     // the flag is not set yet
  status.host_flags = PIANO_USBC_HOST_OWN_BUS_GUARD | PIANO_USBC_HOST_BOARD_ACKED;
  assert(!sourcePowerSettled(status, 20));                     // the board flags alone are not the settle
  status.host_flags |= PIANO_USBC_HOST_POWER_SETTLED;
  assert(sourcePowerSettled(status, 20));
  assert(!sourcePowerSettled(status, 201));                    // outside the freshness window
  assert(!sourcePowerSettled(status, 19));                     // not yet valid
  const auto stale = status;
  assert(sourcePowerSettled(stale, 150));
  status.version--;
  assert(!sourcePowerSettled(status, 20));                     // a foreign version never counts
  status.version++;

  // The settle flag rides the same observation the permit does: the ticket chain is
  // settled flag fresh -> permit requested -> permit committed -> loan. Nothing begins while unsettled.
  status.host_flags |= PIANO_USBC_HOST_SOURCE_LEASE;
  status.source_ticket = 7;
  status.source_expires_ms = 100;
  assert(sourcePowerSettled(status, 20) && piano_usbc_source_valid(&status, 7, 20));

  // (b) the Mac plugged at boot: a DFP that powers the bus. The role decision is device, we sink (vbus 0),
  // needsSource is false — no ticket is ever begun, CP/MiPPS charging is untouched by the host stack.
  PianoUsbcObservation mac{};
  mac.version = PIANO_USBC_OBSERVATION_VERSION;
  mac.owned = mac.ready = mac.valid = 1;
  mac.connector = 1;
  mac.generation = 5;
  mac.updated_ms = 20;
  mac.expires_ms = 200;
  mac.ucsi_version = kV1_2;
  mac.status_bytes = 9;
  mac.status[2] = kModeDefault | (1u << 3) | (kPartnerFlagUsb << 5);   // connected, the partner provides (we sink)
  mac.status[3] = kPartnerDfp << 5;
  PortWitnesses w;
  w.gpioRead = true;
  assert(observePort(w, mac, 20));
  const PortView v = portView(w);
  assert(v.known && v.connected && v.vbus == 0);
  assert(v.role.role == Role::device);
  assert(!hostGate(true, v, false) && !hostGate(true, v, true));   // a DFP never opens the host gate
  const bool realAppleLoan = true;
  const bool needsSource = realAppleLoan && v.vbus == 1;
  assert(!needsSource);                                            // no source loan while we sink
  assert(!sourcePowerSettled(mac, 20));                            // PianoPower never publishes it here (reverseVbus=0)
}

int main()
{
  testActiveEndpoints();
  testStorageAndSleep();
  testStrictGate();
  testFaultReturn();
  testRepeater();
  testSourceSettleAndDfp();
  std::puts("b7_loan_host: PASS");
}
