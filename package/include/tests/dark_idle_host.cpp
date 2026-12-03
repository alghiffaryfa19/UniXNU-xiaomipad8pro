// SPDX-License-Identifier: GPL-2.0-or-later
// Host test of PianoDarkIdle.h (piano-dark-idle): the slot phases (enter, abort, recall, leave), the owner's dark / pre-lit / mask
// transitions, the pre-lit ordering on a model of the display-on call (every waited slot lit before the backlight, the GPU's DDR vote up
// before PianoDpu's up-switch, PianoDpu back before the backlight), the entering race under threads, the state line, the drivers'
// numbers, and mask 0 doing nothing.
//   c++ -std=c++20 -Wall -Wextra -Werror -I.. dark_idle_host.cpp -o /tmp/dark_idle_host && /tmp/dark_idle_host
#include "PianoDarkIdle.h"

#include <atomic>
#include <stdio.h>
#include <stdlib.h>
#include <string>
#include <thread>
#include <vector>

using namespace pianodark;

static int failures;
#define CHECK(c) do { if (!(c)) { ++failures; fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

static void attachAll(Block &b)
{
  for (uint32_t s = 0; s < kSlots; ++s) attach(b, s);
}

// A driver as each kext writes it: next() -> enterBegin/apply/enterEnd, or apply lit/leaveDone. `darkApplied` is its branch.
struct Driver {
  Block *b;
  uint32_t slot;
  bool darkApplied = false;
  unsigned applies = 0, undos = 0;
  void turn(uint64_t nowUs)
  {
    switch (next(*b, slot)) {
      case Action::enter:
        if (!enterBegin(*b, slot)) break;
        darkApplied = true;
        ++applies;
        if (!enterEnd(*b, slot, nowUs / 1000)) {
          darkApplied = false;
          ++undos;
          leaveDone(*b, slot, nowUs);
        }
        break;
      case Action::leave:
        darkApplied = false;
        leaveDone(*b, slot, nowUs);
        break;
      case Action::none: break;
    }
  }
};

static void testPhases()
{
  Block b;
  init(b, kBitsAll);
  CHECK(valid(&b));
  attachAll(b);
  Driver gpu{&b, kSlotGpu};
  gpu.turn(1000);
  CHECK(!gpu.darkApplied && load(b.slots[kSlotGpu].phase) == kLit);   // lit display: nothing
  CHECK(ownerDark(b, 10));
  CHECK(!ownerDark(b, 11));   // only once
  CHECK(wanted(b, kSlotGpu) && wanted(b, kSlotBt));
  gpu.turn(20000);
  CHECK(gpu.darkApplied && load(b.slots[kSlotGpu].phase) == kDark && load(b.slots[kSlotGpu].enters) == 1);
  gpu.turn(21000);   // idempotent
  CHECK(gpu.applies == 1);
  uint32_t gen = 0, moved = 0;
  const uint32_t wait = ownerLitBegin(b, 50000, &gen, &moved);
  CHECK(!load(b.dark) && gen == 1);
  CHECK(wait == (1u << kSlotGpu) && moved == (1u << kSlotGpu));
  CHECK(ownerLitPending(b, wait) == wait);
  gpu.turn(53000);
  CHECK(!gpu.darkApplied && ownerLitPending(b, wait) == 0);
  CHECK(load(b.slots[kSlotGpu].ackGen) == 1 && load(b.slots[kSlotGpu].lastLitUs) == 3000 && load(b.slots[kSlotGpu].returns) == 1);
  // nothing dark: the pre-lit point moves nothing and has nothing to wait for
  const uint32_t again = ownerLitBegin(b, 60000, &gen, &moved);
  CHECK(again == 0 && moved == 0 && gen == 0);
}

static void testAbortAndRecall()
{
  Block b;
  init(b, kBitGpu);
  attachAll(b);
  ownerDark(b, 1);
  // entering, then the owner's pre-lit point before enterEnd: the driver undoes and reports lit
  CHECK(next(b, kSlotGpu) == Action::enter);
  CHECK(enterBegin(b, kSlotGpu));
  uint32_t gen = 0, moved = 0;
  const uint32_t wait = ownerLitBegin(b, 5000, &gen, &moved);
  CHECK(wait == (1u << kSlotGpu) && load(b.slots[kSlotGpu].phase) == kLeaving);
  CHECK(!enterEnd(b, kSlotGpu, 6));
  leaveDone(b, kSlotGpu, 7000);
  CHECK(load(b.slots[kSlotGpu].aborts) == 1 && load(b.slots[kSlotGpu].phase) == kLit && ownerLitPending(b, wait) == 0);
  // the wish gone between next() and enterBegin: no entry
  ownerDark(b, 10);
  CHECK(next(b, kSlotGpu) == Action::enter);
  store(b.dark, 0);
  CHECK(!enterBegin(b, kSlotGpu) && load(b.slots[kSlotGpu].phase) == kLit);
  // a mask write that clears the bit while dark: the slot recalled, no wait
  ownerDark(b, 20);   // dark again? it was cleared by hand above: dark=0 -> 1
  Driver gpu{&b, kSlotGpu};
  gpu.turn(21000);
  CHECK(gpu.darkApplied);
  CHECK(ownerSetMask(b, 0, 22));
  CHECK(load(b.slots[kSlotGpu].phase) == kLeaving);
  gpu.turn(23000);
  CHECK(!gpu.darkApplied && load(b.slots[kSlotGpu].phase) == kLit);
  gpu.turn(24000);
  CHECK(!gpu.darkApplied);   // the bit off: no re-entry while dark
  // the bit set again while dark: message, the driver enters
  CHECK(ownerSetMask(b, kBitGpu, 25));
  gpu.turn(26000);
  CHECK(gpu.darkApplied);
  // unregistered slots are never waited for
  Block c;
  init(c, kBitsAll);
  attach(c, kSlotCpu);
  ownerDark(c, 1);
  Driver cpu{&c, kSlotCpu};
  cpu.turn(2000);
  const uint32_t w = ownerLitBegin(c, 3000, &gen, &moved);
  CHECK(w == (1u << kSlotCpu));
}

static void testMaskZero()
{
  Block b;
  init(b, 0);
  attachAll(b);
  CHECK(!ownerDark(b, 1));   // dark, but no bit: no message
  for (uint32_t s = 0; s < kSlots; ++s) CHECK(next(b, s) == Action::none && !wanted(b, s));
  uint32_t gen = 1, moved = 1;
  CHECK(ownerLitBegin(b, 10, &gen, &moved) == 0 && gen == 0 && moved == 0);
  CHECK(load(b.litGen) == 0);
  // bits above the four are ignored
  init(b, 0xf0);
  CHECK(load(b.mask) == 0);
  ownerSetMask(b, 0x1f, 1);
  CHECK(load(b.mask) == kBitsAll);
}

// The display-on call as NativeGopDisplay makes it, on a model: the pre-lit point (GPU, CPU, pollers report lit; the GPU's thread
// raises its DDR vote), then PianoDpu's display-on (its up-switch needs the DDR at the lit floor: it raises it itself first, as
// scanoutRaise does), then the backlight. Asserts the order of events.
struct Model {
  Block b;
  std::vector<std::string> log;
  bool ddrLow = false;     // the GPU's DDR vote at the dark scan-out floor
  unsigned dpuHz = 120;
  bool backlight = true;
  Driver drv[kSlots];
  Model()
  {
    init(b, kBitsAll);
    attachAll(b);
    for (uint32_t s = 0; s < kSlots; ++s) drv[s] = Driver{&b, s};
  }
  void gpuTurn(uint64_t us)
  {
    const bool was = drv[kSlotGpu].darkApplied;
    drv[kSlotGpu].turn(us);
    if (drv[kSlotGpu].darkApplied && dpuHz <= kDisplayDarkHz) ddrLow = true;    // lowers only for a low published rate
    if (was && !drv[kSlotGpu].darkApplied && ddrLow) {
      ddrLow = false;
      log.push_back("gpu-ddr-up");
    }
  }
  void scanoutRaise(unsigned hz)
  {
    if (ddrLow && hz > kDisplayDarkHz) {
      ddrLow = false;
      log.push_back("gpu-ddr-up(raise)");
    }
  }
  void dpuTurn(uint64_t us)
  {
    drv[kSlotDpu].turn(us);
    if (drv[kSlotDpu].darkApplied && dpuHz != kDisplayDarkHz) {
      dpuHz = kDisplayDarkHz;
      log.push_back("dpu-10");
    }
  }
  void dark(uint64_t us)
  {
    backlight = false;
    log.push_back("backlight-off");
    ownerDark(b, us / 1000);
    for (uint32_t s = 0; s < kSlots; ++s)
      if (s != kSlotGpu && s != kSlotDpu) drv[s].turn(us);
    dpuTurn(us + 100000);    // the worker's down-switch, later
    gpuTurn(us + 200000);    // the DCVS thread's next look
  }
  // The display-on call. `gpuLate`: the GPU's thread answers only after the wait bound (the backlight must not wait longer).
  void lit(uint64_t us, bool gpuLate = false)
  {
    uint32_t gen = 0, moved = 0;
    const uint32_t wait = ownerLitBegin(b, us, &gen, &moved);
    log.push_back("prelit");
    // the drivers' callbacks: pollers and the CPU answer at once in this model; the GPU from its thread
    for (uint32_t s = 0; s < kSlots; ++s)
      if (s != kSlotGpu && s != kSlotDpu) drv[s].turn(us + 100);
    if (!gpuLate) gpuTurn(us + 2000);
    const uint32_t left = ownerLitPending(b, wait);
    ownerLitEnd(b, gpuLate ? kLitWaitMs * 1000 : 2000, left);
    log.push_back(left ? "prelit-timeout" : "prelit-done");
    // PianoDpu's display-on call: its own lit return, the up-switch (raising the GPU's vote first), the wait for 120 Hz
    if (drv[kSlotDpu].darkApplied || load(b.slots[kSlotDpu].phase) != kLit) drv[kSlotDpu].turn(us + 3000);
    if (dpuHz != 120) {
      scanoutRaise(120);
      CHECK(!ddrLow);   // never 120 Hz on the dark floor
      dpuHz = 120;
      log.push_back("dpu-120");
    }
    backlight = true;
    log.push_back("backlight-on");
    if (gpuLate) gpuTurn(us + 150000);
  }
};

static size_t at(const std::vector<std::string> &log, const char *what)
{
  for (size_t i = 0; i < log.size(); ++i)
    if (log[i] == what) return i;
  return size_t(-1);
}

static void testPreLitOrdering()
{
  Model m;
  m.dark(1000000);
  CHECK(m.dpuHz == kDisplayDarkHz && m.ddrLow);
  for (uint32_t s = 0; s < kSlots; ++s) CHECK(m.drv[s].darkApplied);
  m.log.clear();
  m.lit(5000000);
  for (uint32_t s = 0; s < kSlots; ++s) CHECK(!m.drv[s].darkApplied && load(m.b.slots[s].phase) == kLit);
  // the order: pre-lit, the GPU's DDR up (inside the pre-lit wait), its end, PianoDpu at 120, then the backlight
  CHECK(at(m.log, "prelit") < at(m.log, "gpu-ddr-up"));
  CHECK(at(m.log, "gpu-ddr-up") < at(m.log, "prelit-done"));
  CHECK(at(m.log, "prelit-done") < at(m.log, "dpu-120"));
  CHECK(at(m.log, "dpu-120") < at(m.log, "backlight-on"));
  CHECK(load(m.b.litTimeouts) == 0);

  // a late GPU: the wait ends at its bound, PianoDpu raises the vote itself before 120 Hz, the GPU's answer counts as late
  Model late;
  late.dark(1000000);
  late.log.clear();
  late.lit(5000000, true);
  CHECK(at(late.log, "prelit-timeout") < at(late.log, "gpu-ddr-up(raise)"));
  CHECK(at(late.log, "gpu-ddr-up(raise)") < at(late.log, "dpu-120"));
  CHECK(load(late.b.litTimeouts) == 1 && load(late.b.lastTimeoutSlots) == (1u << kSlotGpu));
  CHECK(load(late.b.slots[kSlotGpu].lateLit) == 1 && load(late.b.slots[kSlotGpu].phase) == kLit);

  // only the display bit: nothing to wait for at the pre-lit point, PianoDpu comes back in its own call
  Model dpuOnly;
  dpuOnly.b.mask = kBitDisplay;
  dpuOnly.dark(1000000);
  CHECK(dpuOnly.dpuHz == kDisplayDarkHz && !dpuOnly.ddrLow && !dpuOnly.drv[kSlotGpu].darkApplied);
  uint32_t gen = 0, moved = 0;
  CHECK(ownerLitBegin(dpuOnly.b, 2000000, &gen, &moved) == 0 && moved == (1u << kSlotDpu) && gen == 1);
}

// The entering race under threads: the owner flips dark / lit while a driver thread tries to enter; at each lit point either the owner
// saw the slot (and waits for it) or the driver saw the display lit. Never a driver left dark on a lit display.
static void testEnteringRace()
{
  Block b;
  init(b, kBitGpu);
  attach(b, kSlotGpu);
  std::atomic<bool> stop{false};
  std::atomic<unsigned> darkWhileLit{0};
  std::thread driver([&] {
    Driver d{&b, kSlotGpu};
    uint64_t t = 0;
    while (!stop.load()) d.turn(++t);
    d.turn(++t);
  });
  for (int i = 0; i < 20000; ++i) {
    ownerDark(b, uint64_t(i));
    uint32_t gen = 0, moved = 0;
    const uint32_t wait = ownerLitBegin(b, uint64_t(i) * 10 + 5, &gen, &moved);
    // wait for the driver to answer (it spins)
    for (int k = 0; k < 1000000 && ownerLitPending(b, wait); ++k) std::this_thread::yield();
    if (ownerLitPending(b, wait)) ++failures;
    // lit now: the slot must not be dark (entering is allowed only transiently and must then fail its wish check)
    if (load(b.slots[kSlotGpu].phase) == kDark) darkWhileLit.fetch_add(1);
  }
  stop.store(true);
  driver.join();
  CHECK(darkWhileLit.load() == 0);
  CHECK(load(b.slots[kSlotGpu].phase) == kLit);
  CHECK(load(b.slots[kSlotGpu].enters) == load(b.slots[kSlotGpu].returns) - load(b.slots[kSlotGpu].aborts));
}

static void testStateLine()
{
  Block b;
  init(b, kBitDisplay | kBitPollers);
  attach(b, kSlotDpu);
  attach(b, kSlotWifi);
  ownerDark(b, 1000);
  Driver w{&b, kSlotWifi};
  w.turn(1001000);
  did(b, kSlotWifi, "aspm L1 asked, back-off %u ms", 20u);
  store(b.slots[kSlotDpu].value, 10);
  char text[3000];
  const size_t n = stateLine(b, 2000, text, sizeof text);
  CHECK(n == strlen(text));
  const std::string s(text);
  CHECK(s.find("mask=9 display=dark dark_ms=1000") == 0);
  CHECK(s.find("bit0_display=armed:1,active:1,transitions:1") != std::string::npos);
  CHECK(s.find("bit1_gpu=armed:0,active:0,transitions:0,last_change_ms_ago:-1") != std::string::npos);
  CHECK(s.find("bit3_pollers=armed:1,active:1") != std::string::npos);
  CHECK(s.find("wifi=dark,enters:1") != std::string::npos);
  CHECK(s.find("did:\"aspm L1 asked, back-off 20 ms\"") != std::string::npos);
  CHECK(s.find("dpu=lit,") != std::string::npos && s.find("value:10") != std::string::npos);
  CHECK(s.find("gpu=absent") != std::string::npos);
  // a short buffer stays terminated
  char tiny[40];
  const size_t m = stateLine(b, 2000, tiny, sizeof tiny);
  CHECK(m < sizeof tiny && tiny[m] == 0);
  // a long did is cut, not overrun
  std::string longText(300, 'x');
  did(b, kSlotWifi, "%s", longText.c_str());
  char out[kDidBytes];
  CHECK(readDid(b, kSlotWifi, out, sizeof out) && strlen(out) == kDidBytes - 1);
}

static void testNumbers()
{
  // CPU: the tick only at the base tier and while dark; never shortened
  CHECK(cpuTickMs(20, true, true) == 250 && cpuTickMs(20, true, false) == 20 && cpuTickMs(20, false, true) == 20);
  CHECK(cpuTickMs(1000, true, true) == 1000);
  CHECK(cpuFwCheckMs(1000, true) == 10000 && cpuFwCheckMs(1000, false) == 1000 && cpuFwCheckMs(60000, true) == 60000);
  // ADSP: 200 ms only dark, steady, and quiet for a second
  CHECK(adspSliceMs(20, 20, true, 5000, 3000) == 200);
  CHECK(adspSliceMs(20, 20, true, 5000, 4500) == 20);    // a doorbell half a second ago (a stream)
  CHECK(adspSliceMs(1, 20, true, 5000, 0) == 1);         // a reply pending
  CHECK(adspSliceMs(20, 20, false, 5000, 0) == 20);
  CHECK(adspSliceMs(20, 20, true, 5000, 0) == 200);      // never an event: quiet
  // charger, power key, Wi-Fi, Bluetooth
  CHECK(chargerFloorMs(200, true) == 1000 && chargerFloorMs(200, false) == 200);
  CHECK(powerKeyDarkMs(0, true) == 100 && powerKeyDarkMs(0, false) == 0 && powerKeyDarkMs(150, false) == 150);
  CHECK(backoffMs(0, true, kWifiBackoffMs) == 20 && backoffMs(0, false, kWifiBackoffMs) == 0 && backoffMs(50, true, kWifiBackoffMs) == 50);
  CHECK(backoffMs(0, true, kBtBackoffMs) == 10);
  // the bits of the slots
  CHECK(slotBit(kSlotDpu) == kBitDisplay && slotBit(kSlotGpu) == kBitGpu && slotBit(kSlotCpu) == kBitCpu);
  for (uint32_t s = kSlotAdsp; s < kSlots; ++s) CHECK(slotBit(s) == kBitPollers);
  CHECK(slotBit(kSlots) == 0 && !(kWaitSlots & (1u << kSlotDpu)) && (kWaitSlots & (1u << kSlotBt)));
}

static void testPollerCadence()
{
  struct Poller {
    uint32_t slot, lit, dark;
  };
  const Poller pollers[] = {
    {kSlotWifi, 20, kWifiJoinIdleMs}, {kSlotWifi, 50, kWifiPrinterMs}, {kSlotWifi, 50, kWifiRestartMs},
    {kSlotWifi80211, 250, kWifiAssociationMs}, {kSlotAdc, 5000, kAdcRoundMs},
    {kSlotBacklight, 1000, kBacklightPollMs}, {kSlotTouch, 200, kTouchMutedMs}, {kSlotKeyboard, 200, kKeyboardDetachedMs}
  };
  Block b;
  init(b, kBitGpu);
  attachAll(b);
  auto check = [&](bool dark) {
    for (const auto &p : pollers) {
      CHECK(backoffMs(p.lit, wanted(b, p.slot), p.dark) == (dark ? p.dark : p.lit));
      CHECK(backoffMs(p.lit, false, p.dark) == p.lit);   // driver-specific work is allowed to keep its cadence
    }
    CHECK(wanted(b, kSlotGpuLogger) == dark);
  };
  check(false);
  ownerDark(b, 1);
  check(false);   // bit 1 alone does not gate the logger or any other poller
  CHECK(ownerSetMask(b, kBitPollers, 2));
  check(true);
  for (uint32_t slot = kSlotWifi; slot < kSlots; ++slot) {
    CHECK(enterBegin(b, slot));
    CHECK(enterEnd(b, slot, 3));
  }
  uint32_t moved;
  ownerLitBegin(b, 4000, nullptr, &moved);
  check(false);   // reschedule from the lit period even before acknowledging recall
  for (uint32_t slot = kSlotWifi; slot < kSlots; ++slot) {
    CHECK(moved & (1u << slot));
    leaveDone(b, slot, 4001);
  }
  CHECK(ownerLitPending(b, moved) == 0);
  ownerDark(b, 5);
  check(true);
  ownerSetMask(b, 0, 6);
  check(false);
}

int main()
{
  testPhases();
  testAbortAndRecall();
  testMaskZero();
  testPreLitOrdering();
  testEnteringRace();
  testStateLine();
  testNumbers();
  testPollerCadence();
  if (failures) {
    fprintf(stderr, "dark_idle_host: %d failure(s)\n", failures);
    return 1;
  }
  printf("dark_idle_host: ok\n");
  return 0;
}
