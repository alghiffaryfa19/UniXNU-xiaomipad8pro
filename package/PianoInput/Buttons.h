// SPDX-License-Identifier: GPL-2.0-or-later
// piano's three physical keys, read from the PMICs (the local bring-up notes, touch-native-plan.md section 3; the same registers
// as piano-uefi's KeypadDeviceLib, on which the UniXNU menu runs at EL1 on this tablet):
//   power  PMK8550 PON, SID 0 base 0x1300 (PPID 0x013), INT_RT_STS 0x10 bit 7 (KPDPWR), active high; Ubuntu's pon_pwrkey
//          DT route is IRQ_TYPE_EDGE_BOTH, so this read observes the same press/release state without changing the PMIC latch.
//   vol-   the same register, bit 6 (RESIN), active high
//   vol+   PM8550 GPIO6, SID 1 base 0x8D00 (PPID 0x18D), INT_RT_STS 0x10 bit 0, active low
// Polled and debounced here; no interrupt is configured and no PMIC register is written. The polling adapts (docs/power-irq.md):
// every kPollMs while a key is down or changing and for kActiveHoldMs after, every piano-input-idle ms otherwise.
#ifndef PIANO_INPUT_BUTTONS_H
#define PIANO_INPUT_BUTTONS_H
#include <stdint.h>
#include "HidReports.h"
#include "../common/PianoIrq.h"

namespace pianoinput {

constexpr uint16_t kPonPpid = 0x013, kVolUpGpioPpid = 0x18d;
constexpr uint8_t kRegType = 0x04, kRegSubtype = 0x05, kRegRtStatus = 0x10, kRegGpioMode = 0x40, kRegGpioEnable = 0x46;
// The peripherals' interrupt block (read once at start, for the interrupt path's facts; never written): SET_TYPE, POLARITY_HIGH,
// POLARITY_LOW, EN_SET (reads back the enables), LATCHED_STS, PENDING_STS.
constexpr uint8_t kRegIntSetType = 0x11, kRegIntPolarityHigh = 0x12, kRegIntPolarityLow = 0x13, kRegIntEnable = 0x15,
                  kRegIntLatched = 0x18, kRegIntPending = 0x19;
constexpr uint8_t kRegIntClear = 0x14;   // LATCHED_CLR: the latched key bits written here clear them (Linux's pon_pwrkey ack)
constexpr uint8_t kPonPower = 0x80, kPonVolumeDown = 0x40, kGpioLevel = 0x01;
constexpr uint32_t kPollMs = 10, kDebounceMs = 32;
// Adaptive polling: the idle period's default, and how long after the last key activity the 10 ms polling continues. A press is
// seen when it lasts at least the idle period plus the debounce (40 + 32 + one 10 ms sample: ~82 ms; a deliberate press is
// 100 ms or more); the first sample of a press is at most one idle period late.
constexpr uint32_t kIdlePollMs = 40, kActiveHoldMs = 1000, kIdlePollMaxMs = 200;

// The keys held in one sample, as the bits of the buttons report.
inline uint8_t decodeKeys(uint8_t pon, uint8_t gpio)
{
  return uint8_t(((pon & kPonPower) ? kKeyPower : 0) | ((pon & kPonVolumeDown) ? kKeyVolumeDown : 0) |
                 ((gpio & kGpioLevel) ? 0 : kKeyVolumeUp));
}

// A key changes state after its new state has been read for kDebounceMs. An unreadable key is released after a sustained fault
// so HID cannot get stuck. A fault-induced release cannot rearm a key. A key held at start or resume is ignored
// until it has been observed up.
class Debounce {
 public:
  // Returns the keys to report as down after the sample taken at `ms` (milliseconds, any origin).
  uint8_t update(bool valid, uint8_t keys, uint64_t ms)
  {
    return updateKeys(valid ? kKeysAll : 0, keys, ms);
  }
  uint8_t updateKeys(uint8_t validKeys, uint8_t keys, uint64_t ms)
  {
    uint8_t down = 0;
    for (unsigned i = 0; i < sizeof kBits; ++i) {
      Key &k = state_[i];
      const bool valid = validKeys & kBits[i];
      const bool power = kBits[i] == kKeyPower;
      const bool pressed = valid && (keys & kBits[i]);
      if (power && valid && resume_) {
        // The kernel has already waited for the wake press's release. A first good
        // up sample can arm the next press immediately; held at resume stays ignored.
        k.armed = !pressed;
        resume_ = false;
      }
      if (!k.primed || pressed != k.candidate || ms < k.since) {
        k.candidate = pressed;
        k.since = ms;
        k.primed = true;
      } else if (ms - k.since >= kDebounceMs) {
        // After a synthetic release, wait for real up before allowing another press. A volume key already
        // known up before an outage can still report its next press. Power is always disarmed on sustained loss.
        if (!pressed && (valid || k.stable || power)) k.armed = valid;
        k.stable = pressed;
        k.settled = true;
      }
      if (k.stable && k.armed) down |= kBits[i];
    }
    return down;
  }
  void resetAfterSleep()
  {
    *this = Debounce();
    resume_ = true;
  }
  // A key reads down, is held down, or a change is being debounced: poll fast.
  bool busy() const
  {
    for (const Key &k : state_)
      if (k.candidate || k.stable || !k.settled) return true;
    return false;
  }

 private:
  static constexpr uint8_t kBits[] = {kKeyPower, kKeyVolumeUp, kKeyVolumeDown};
  struct Key {
    bool candidate = false, stable = false, armed = false, primed = false, settled = false;
    uint64_t since = 0;
  };
  Key state_[sizeof kBits];
  bool resume_ = false;
};

// The poll loop's period: kPollMs while the keys are busy and kActiveHoldMs after, then idleMs (piano-input-idle; 0, or anything
// not above kPollMs: kPollMs always, the old behaviour; capped at kIdlePollMaxMs).
struct PollPlan {
  pianoirq::Backoff backoff;
  explicit PollPlan(uint32_t idleMs)
    : backoff(pianoirq::backoff(kPollMs, clampIdle(idleMs), clampIdle(idleMs), kActiveHoldMs, 0)) {}
  static uint32_t clampIdle(uint32_t ms) { return ms <= kPollMs ? kPollMs : ms > kIdlePollMaxMs ? kIdlePollMaxMs : ms; }
  bool adaptive() const { return backoff.idleMs > kPollMs; }
  // After a sample at nowMs: the sleep before the next one.
  uint32_t next(const Debounce &f, uint64_t nowMs)
  {
    if (f.busy()) backoff.activity(nowMs);
    return backoff.periodMs(nowMs);
  }
  bool fast(uint64_t nowMs) const { return backoff.tier(nowMs) == 0; }
};

// The idle period while the display is off (piano-input-dark=MS, 2026-11-12; 0, the default: as lit; docs/power.md "Idle wakeups
// by driver"): only the idle period stretches (a busy key keeps kPollMs), at most kIdlePollMaxMs (setPowerState's park waits 500 ms
// for the thread). A press must then be seen by one sample and held kDebounceMs: one shorter than about the period plus the debounce
// can be missed in the dark (the shortest always reported is checked on the host: buttons_host testDarkPolling), so opt-in until a
// test of short presses on the tablet.
inline uint32_t clampDark(uint32_t ms) { return ms > kIdlePollMaxMs ? kIdlePollMaxMs : ms; }
inline uint32_t darkPeriod(uint32_t period, bool dark, uint32_t darkMs)
{
  if (!dark || period <= kPollMs) return period;
  const uint32_t d = clampDark(darkMs);
  return d > period ? d : period;
}
// piano-dark-idle bit 3 (2026-11-29, include/PianoDarkIdle.h kPowerKeyMs): the idle period while the display-off mode holds, unless
// piano-input-dark asked its own (userDark: that argument is in force and the display is dark). A key being busy keeps 10 ms either way.
// A press is then seen when it lasts kDarkIdlePollMs + kDebounceMs + one 10 ms sample at worst (142 ms; 82 ms lit).
constexpr uint32_t kDarkIdlePollMs = 100;
inline uint32_t darkIdlePeriod(uint32_t period, bool userDark, uint32_t userDarkMs, bool darkIdle)
{
  if (userDark) return darkPeriod(period, true, userDarkMs);
  return darkPeriod(period, darkIdle, kDarkIdlePollMs);
}

// ------------------------------------------------------------------- the PMIC periph interrupt (piano-input-irq, 2026-12-01)
// The keys' interrupts reach the CPU through the SPMI arbiter's summary line (PDC pin 1 -> SPI 746, level high; docs/power-irq.md
// 2.4, Linux pm8941-pwrkey.c's request_irq on the PON periph): the arbiter accumulates each APID's periph interrupts in its owner
// channel page (chnls 0x0c500000 + 0x1000 * APID) at these offsets, the summary asserts while any enabled accumulator word is set,
// and the entry clears the word (the line drops). Pure parts host-tested with buttons_host.cpp.
constexpr uint32_t kAccEnable = 0x100, kAccStatus = 0x104, kAccClear = 0x108;   // in the APID's chnls page
constexpr uint32_t kAccEnableBit = 1u << 0;
// The keys' interrupt bits per peripheral: PON KPDPWR (bit 7) and RESIN (bit 6), PM8550 GPIO6 (bit 0).
constexpr uint32_t kAccKeys[2] = {kPonPower | kPonVolumeDown, kGpioLevel};
// The wait with the interrupt live: the idle periods (piano-input-idle, the dark tiers) give way to kIrqGuardMs -- the poll
// that stands in when the line never delivers (a press is then seen at kIrqGuardMs + kDebounceMs + one 10 ms sample at worst,
// 142 ms, instead of the 40 ms polls' 82 ms; delivering, the thread wakes only on a key). A busy key keeps the 10 ms PollPlan
// period either way (so does a simulated press's sample-soon period).
constexpr uint32_t kIrqGuardMs = 100;
inline uint32_t irqWaitPeriod(uint32_t period, bool irqLive) { return irqLive && period > kPollMs ? kIrqGuardMs : period; }
// One handler entry over one APID's accumulator word: the whole word is cleared (only the keys' enables are ours, but any bit
// left set would hold the level line); *cleared gets that word. True when a key bit was in it (the caller kicks the poll thread);
// false means the entry found no key (a stray: the caller's storm-guard input).
inline bool accEntry(uint32_t status, uint32_t keys, uint32_t *cleared)
{
  if (!status) return false;
  *cleared = status;
  return status & keys;
}
// The misses' check, thread side: the peripherals' LATCHED_STS still shows a key edge the handler never answered
// (`entries` unchanged since the last latched check). `limit` silent edges in a row declare the line dead (polled from then on).
inline bool irqSilentEdge(bool keyLatched, uint64_t entries, uint64_t *entriesAtCheck)
{
  if (!keyLatched) return false;
  const bool silent = entries == *entriesAtCheck;
  *entriesAtCheck = entries;
  return silent;
}

}  // namespace pianoinput
#endif
