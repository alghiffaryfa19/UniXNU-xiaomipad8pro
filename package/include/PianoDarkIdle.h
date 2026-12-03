// SPDX-License-Identifier: GPL-2.0-or-later
// piano-dark-idle (2026-11-29): one display-off mode every driver follows, the portable part (host test include/tests/
// dark_idle_host.cpp). The kernel side, the helper a driver uses, is pianopower::DarkIdle in PianoPowerContract.h; the owner (the
// mask, the sysctls, the pre-lit wait) is NativeGopDisplay. docs/power.md "Dark idle" is the design; the private analysis is
// host-checks/20261129-soc-sleep/ANALYSIS.md section 4 L1.
//
// Display sleep used to clear BL_EN and stop the VBL tick and nothing else: the panel kept scanning at 120 Hz, the GPU stayed in P0, the
// CPU floors and every poller ran as lit. With piano-dark-idle=MASK (boot) or machdep.piano_dark_idle=MASK (root, live) each driver
// whose bit is set takes its display-off branch while the display is dark:
//   bit 0 (1)  display: PianoDpu's idle refresh at the family floor (10 Hz) while dark, the scan-out published (piano-display-scanout);
//   bit 1 (2)  GPU: PianoA830's CX-keeping slumber after 100 ms of quiet, the DDR idle vote at the dark scan-out's floor, the DCVS
//              service thread parked while slumbered;
//   bit 2 (4)  CPU: PianoThermal's external-power CPU / GPU floors released, the governor tick 250 ms while cool, the firmware level
//              check every 10 s;
//   bit 3 (8)  pollers and links: the ADSP thread 200 ms with no reply pending, the charger policy thread 1 s, the power-key poll
//              100 ms, Wi-Fi ASPM L1 and longer idle maintenance waits, Bluetooth waits on host/UART activity with no links.
//              The ADC, GPU logger, backlight, touch and keyboard also reduce their idle checks.
// Default 0: nothing changes (no driver enters a dark branch, the pre-lit point waits for nothing).
//
// The order (docs/power.md "Dark idle"): dark = NativeGopDisplay's display-power message going off (after the backlight is dark);
// lit = the pre-lit point, BEFORE PianoDpu's up-switch and before the backlight: the owner clears `dark`, moves every slot that is dark
// (or entering) to leaving, messages the drivers and waits (kLitWaitMs at most) until each of them except PianoDpu reported lit. PianoDpu
// comes back in its own display-on call right after (it waits for 120 Hz, as before), so the GPU's DDR vote is back up before the panel
// scans at 120 Hz again; a PianoDpu up-switch at any other time (a setting, a failure's recovery) raises the GPU's vote first itself
// (pianopower::DarkIdle::scanoutRaise).
//
// A slot's phase, per driver, with every transition a compare-and-swap (any thread):
//   lit -> entering (the driver: enterBegin) -> dark (enterEnd) ; dark or entering -> leaving (the owner: litBegin, or a mask write
//   that clears the bit) -> lit (the driver: leaveDone). A driver that finds its slot leaving while entering (enterEnd fails) undoes
//   what it did and reports lit. enterBegin looks at the wish again after its swap: with the owner's store of `dark = 0` before its
//   scan (both sequentially consistent), either the owner sees the slot entering, or the driver sees the display lit; never both
//   missed.
#ifndef PIANO_DARK_IDLE_H
#define PIANO_DARK_IDLE_H

#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#ifdef KERNEL
#include <libkern/libkern.h>   // vsnprintf
#else
#include <stdio.h>
#endif

namespace pianodark {

constexpr uint32_t kBitDisplay = 1u, kBitGpu = 2u, kBitCpu = 4u, kBitPollers = 8u, kBitsAll = 15u, kBits = 4;

enum Slot : uint32_t {
  kSlotDpu = 0,    // PianoDpu (bit 0)
  kSlotGpu,        // PianoA830 (bit 1)
  kSlotCpu,        // PianoThermal (bit 2)
  kSlotAdsp,       // PianoPower's ADSP thread (bit 3)
  kSlotCharger,    // PianoPower's policy thread (bit 3)
  kSlotPowerKey,   // PianoInput (bit 3)
  kSlotWifi,       // PianoWifi (bit 3)
  kSlotBt,         // PianoBluetooth (bit 3)
  kSlotWifi80211,
  kSlotAdc,
  kSlotGpuLogger,
  kSlotBacklight,
  kSlotTouch,
  kSlotKeyboard,
  kSlots
};
constexpr uint32_t slotBit(uint32_t s)
{
  return s == kSlotDpu ? kBitDisplay : s == kSlotGpu ? kBitGpu : s == kSlotCpu ? kBitCpu : s < kSlots ? kBitPollers : 0u;
}
inline const char *slotName(uint32_t s)
{
  static const char *const names[kSlots] = {"dpu", "gpu", "cpu", "adsp", "charger", "power-key", "wifi", "bt",
                                           "wifi-80211", "adc", "gpu-logger", "backlight", "touch", "keyboard"};
  return s < kSlots ? names[s] : "?";
}
inline const char *bitName(uint32_t bit)
{
  return bit == kBitDisplay ? "display" : bit == kBitGpu ? "gpu" : bit == kBitCpu ? "cpu" : bit == kBitPollers ? "pollers" : "?";
}
// The slots the owner waits for at the pre-lit point: all but PianoDpu, which comes back in its own display-on call right after.
constexpr uint32_t kWaitSlots = ((1u << kSlots) - 1u) & ~(1u << kSlotDpu);

enum Phase : uint32_t { kLit = 0, kEntering = 1, kDark = 2, kLeaving = 3 };
inline const char *phaseName(uint32_t p)
{
  return p == kLit ? "lit" : p == kEntering ? "entering" : p == kDark ? "dark" : p == kLeaving ? "leaving" : "?";
}

// The numbers of the modes (one place: the drivers, the state line and docs/power.md agree).
constexpr unsigned kDisplayDarkHz = 10;          // the 120 Hz VFP family's floor (PianoDpu DpuModes.h vfpRate)
constexpr uint32_t kGpuSlumberMs = 100;          // the CX-keeping slumber's quiet time while dark
constexpr uint32_t kGpuParkMs = 60000;           // the DCVS service thread's longest sleep while dark and slumbered
constexpr uint32_t kCpuTickMs = 250;             // the governor's tick while dark and cool (lit: 20 ms with the perf policy)
constexpr uint32_t kCpuFwCheckMs = 10000;        // the firmware level check while dark (lit: piano-cpufreq-fw-check-ms, 1 s)
constexpr uint32_t kAdspSliceMs = 200;           // the ADSP thread's slice while dark, no reply pending, quiet (lit: 20 ms)
constexpr uint32_t kAdspQuietMs = 1000;          // ... quiet: no doorbell or send for this long (an audio stream keeps it lit)
constexpr uint32_t kChargerMs = 1000;            // the charger policy thread's floor while dark (lit: 200 ms)
constexpr uint32_t kPowerKeyMs = 100;            // the power key's idle poll while dark (lit: piano-input-idle, 40 ms)
constexpr uint32_t kWifiBackoffMs = 20;          // Wi-Fi's associated poll back-off cap while dark (lit: piano-wifi-poll-backoff)
constexpr uint32_t kBtBackoffMs = 10;            // the Bluetooth worker's back-off cap while dark (lit: piano-bt-poll-backoff)
constexpr uint32_t kLitWaitMs = 100;             // the owner's bound on the pre-lit wait (the backlight goes on after it anyway)
constexpr uint32_t kWifiJoinIdleMs = 100;
constexpr uint32_t kWifiPrinterMs = 250;
constexpr uint32_t kWifiRestartMs = 250;
constexpr uint32_t kWifiAssociationMs = 1000;
constexpr uint32_t kAdcRoundMs = 10000;
constexpr uint32_t kAdcEocMs = 5;
constexpr uint32_t kBacklightPollMs = 4000;
constexpr uint32_t kTouchMutedMs = 1000;
constexpr uint32_t kKeyboardDetachedMs = 500;

constexpr uint32_t kMagic = 0x50444b31u;   // "PDK1"
constexpr uint32_t kVersion = 2;
constexpr unsigned kDidBytes = 96;

struct SlotWords {
  uint32_t registered;    // 1 once the driver attached to the block
  uint32_t phase;         // Phase
  uint32_t value;         // the driver's own number for the state line (PianoDpu: the scan-out rate in Hz)
  uint32_t enters, returns, aborts;   // dark branches taken, lit returns, entries undone because the display came back
  uint32_t ackGen;        // the owner's litGen the driver's last lit return answered
  uint32_t lastLitUs, maxLitUs;       // from the owner's lit request to the driver's lit report
  uint32_t lateLit;       // lit reports that came after the owner stopped waiting
  uint64_t lastChangeMs;  // the owner's clock at the driver's last transition
  uint32_t didSeq;        // odd while `did` is being written
  char did[kDidBytes];    // what the driver says it did last (its own words)
};

struct Block {
  uint32_t magic, version, size;
  uint32_t mask;          // machdep.piano_dark_idle
  uint32_t dark;          // the display is dark (from NativeGopDisplay's display-power message; cleared at the pre-lit point)
  uint32_t litGen;        // one per pre-lit point that had slots to bring back
  uint64_t litAtUs;       // when the last one began
  uint64_t darkSinceMs;   // when the display last went dark (0: lit)
  uint32_t darks, lits;   // display-power transitions seen
  uint32_t bitTransitions[kBits];   // each bit's armed-and-dark state changes (active <-> not)
  uint64_t bitChangeMs[kBits];      // and the last one's time
  uint32_t litWaits, litTimeouts, lastLitWaitUs, maxLitWaitUs, lastTimeoutSlots;
  SlotWords slots[kSlots];
};

inline uint32_t load(const uint32_t &w) { return __atomic_load_n(&w, __ATOMIC_SEQ_CST); }
inline void store(uint32_t &w, uint32_t v) { __atomic_store_n(&w, v, __ATOMIC_SEQ_CST); }
inline bool swap(uint32_t &w, uint32_t from, uint32_t to)
{
  return __atomic_compare_exchange_n(&w, &from, to, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
}
inline uint64_t load64(const uint64_t &w) { return __atomic_load_n(&w, __ATOMIC_ACQUIRE); }
inline void store64(uint64_t &w, uint64_t v) { __atomic_store_n(&w, v, __ATOMIC_RELEASE); }

inline bool valid(const Block *b) { return b && b->magic == kMagic && b->version == kVersion && b->size == sizeof(Block); }
inline bool bitActive(const Block &b, uint32_t bit) { return (load(b.mask) & bit) && load(b.dark); }
// The driver's wish: its bit armed and the display dark.
inline bool wanted(const Block &b, uint32_t slot) { return bitActive(b, slotBit(slot)); }

// ---- the owner (NativeGopDisplay) ----------------------------------------------------------------------------------------------

inline void init(Block &b, uint32_t mask)
{
  memset(&b, 0, sizeof b);
  b.magic = kMagic;
  b.version = kVersion;
  b.size = sizeof(Block);
  b.mask = mask & kBitsAll;
}

// The bits' active states before a change (for the transitions of the state line).
inline uint32_t activeBits(const Block &b) { return load(b.dark) ? load(b.mask) & kBitsAll : 0u; }
inline void countBits(Block &b, uint32_t before, uint64_t nowMs)
{
  const uint32_t changed = before ^ activeBits(b);
  for (unsigned i = 0; i < kBits; ++i)
    if (changed & (1u << i)) {
      __atomic_add_fetch(&b.bitTransitions[i], 1u, __ATOMIC_ACQ_REL);
      store64(b.bitChangeMs[i], nowMs);
    }
}

// Slots of the bits in `bits` that are dark or entering go to leaving; returns them (a set of slot bits).
inline uint32_t recall(Block &b, uint32_t bits)
{
  uint32_t moved = 0;
  for (uint32_t s = 0; s < kSlots; ++s) {
    if (!(slotBit(s) & bits) || !load(b.slots[s].registered)) continue;
    // one swap from the phase as read: a driver moving entering -> dark between two fixed swaps would be missed
    for (;;) {
      const uint32_t ph = load(b.slots[s].phase);
      if (ph != kDark && ph != kEntering) break;
      if (swap(b.slots[s].phase, ph, kLeaving)) {
        moved |= 1u << s;
        break;
      }
    }
  }
  return moved;
}

// The display went dark (NativeGopDisplay's display-power message off). True when a bit became active (message the drivers).
inline bool ownerDark(Block &b, uint64_t nowMs)
{
  if (load(b.dark)) return false;
  const uint32_t before = activeBits(b);
  store(b.dark, 1);
  store64(b.darkSinceMs, nowMs);
  __atomic_add_fetch(&b.darks, 1u, __ATOMIC_ACQ_REL);
  countBits(b, before, nowMs);
  return activeBits(b) != 0;
}

// The pre-lit point: `dark` cleared FIRST, then every slot that is dark or entering moved to leaving. Returns the slots to wait for
// (kWaitSlots of them; PianoDpu's own display-on call follows; poll ownerLitPending) and the generation their lit reports answer
// (*gen; 0: nothing moved). The caller messages the drivers whenever any slot moved (*moved), the PianoDpu one included.
inline uint32_t ownerLitBegin(Block &b, uint64_t nowUs, uint32_t *gen, uint32_t *moved)
{
  const bool wasDark = load(b.dark) != 0;
  const uint32_t before = activeBits(b);
  store(b.dark, 0);   // before the scan: an entering driver either is seen below or sees this (enterBegin)
  store64(b.darkSinceMs, 0);
  if (wasDark) __atomic_add_fetch(&b.lits, 1u, __ATOMIC_ACQ_REL);
  countBits(b, before, nowUs / 1000);
  const uint32_t all = recall(b, kBitsAll);
  if (moved) *moved = all;
  const uint32_t wait = all & kWaitSlots;
  uint32_t g = 0;
  if (all) {
    g = __atomic_add_fetch(&b.litGen, 1u, __ATOMIC_ACQ_REL);
    store64(b.litAtUs, nowUs);
  }
  if (gen) *gen = g;
  return wait;
}

// Which of `waiting` have not reported lit yet (still leaving: leaveDone stores the answer, then lit).
inline uint32_t ownerLitPending(const Block &b, uint32_t waiting)
{
  uint32_t left = 0;
  for (uint32_t s = 0; s < kSlots; ++s)
    if ((waiting & (1u << s)) && load(b.slots[s].phase) == kLeaving) left |= 1u << s;
  return left;
}

inline void ownerLitEnd(Block &b, uint32_t waitedUs, uint32_t left)
{
  __atomic_add_fetch(&b.litWaits, 1u, __ATOMIC_ACQ_REL);
  store(b.lastLitWaitUs, waitedUs);
  if (waitedUs > load(b.maxLitWaitUs)) store(b.maxLitWaitUs, waitedUs);
  if (left) {
    __atomic_add_fetch(&b.litTimeouts, 1u, __ATOMIC_ACQ_REL);
    store(b.lastTimeoutSlots, left);
  }
}

// machdep.piano_dark_idle written: the new mask; a cleared bit's dark slots go to leaving (nothing waits: the display is dark or the
// slots answer on their own). True when the drivers should be messaged.
inline bool ownerSetMask(Block &b, uint32_t mask, uint64_t nowMs)
{
  const uint32_t old = load(b.mask), before = activeBits(b);
  mask &= kBitsAll;
  store(b.mask, mask);
  countBits(b, before, nowMs);
  const uint32_t moved = recall(b, old & ~mask);
  if (moved) {
    __atomic_add_fetch(&b.litGen, 1u, __ATOMIC_ACQ_REL);
    store64(b.litAtUs, nowMs * 1000);   // the recalled slots' lit latency counts from the write
  }
  return moved != 0 || ((mask & ~old) && load(b.dark));
}

// ---- a driver ------------------------------------------------------------------------------------------------------------------

enum class Action : uint8_t { none, enter, leave };
// What the driver should do now, from its slot's phase and its wish.
inline Action next(const Block &b, uint32_t slot)
{
  const uint32_t ph = load(b.slots[slot].phase);
  if (ph == kLeaving) return Action::leave;
  if (ph == kDark && !wanted(b, slot)) return Action::leave;   // the wish went without a recall (should not happen): back anyway
  if (ph == kLit && wanted(b, slot)) return Action::enter;
  return Action::none;
}

inline void attach(Block &b, uint32_t slot) { store(b.slots[slot].registered, 1); }

// lit -> entering, then the wish again. False: do nothing (already in a phase, or the display came back meanwhile).
inline bool enterBegin(Block &b, uint32_t slot)
{
  SlotWords &w = b.slots[slot];
  if (!swap(w.phase, kLit, kEntering)) return false;
  if (!wanted(b, slot)) {
    // the display came back between next() and here: undo the swap (the owner may have recalled it: leaving -> lit then)
    if (!swap(w.phase, kEntering, kLit)) store(w.phase, kLit);
    return false;
  }
  return true;
}
// entering -> dark once the dark branch is in force. False: the owner recalled it meanwhile; the driver undoes its branch and calls
// leaveDone.
inline bool enterEnd(Block &b, uint32_t slot, uint64_t nowMs)
{
  SlotWords &w = b.slots[slot];
  if (!swap(w.phase, kEntering, kDark)) {
    __atomic_add_fetch(&w.aborts, 1u, __ATOMIC_ACQ_REL);
    return false;
  }
  __atomic_add_fetch(&w.enters, 1u, __ATOMIC_ACQ_REL);
  store64(w.lastChangeMs, nowMs);
  return true;
}
// Back to lit (the driver's lit state in force again): answers the current generation.
inline void leaveDone(Block &b, uint32_t slot, uint64_t nowUs)
{
  SlotWords &w = b.slots[slot];
  const uint32_t gen = load(b.litGen);
  const uint64_t at = load64(b.litAtUs);
  const uint32_t us = at && nowUs >= at ? uint32_t(nowUs - at > 0xffffffffull ? 0xffffffffull : nowUs - at) : 0;
  const uint32_t ph = load(w.phase);
  if (ph == kLit) return;
  store(w.ackGen, gen);
  store(w.lastLitUs, us);
  if (us > load(w.maxLitUs)) store(w.maxLitUs, us);
  if (us > kLitWaitMs * 1000u) __atomic_add_fetch(&w.lateLit, 1u, __ATOMIC_ACQ_REL);
  __atomic_add_fetch(&w.returns, 1u, __ATOMIC_ACQ_REL);
  store64(w.lastChangeMs, nowUs / 1000);
  store(w.phase, kLit);
}

// The driver's own words for the state line (one writer per slot at a time; the reader retries a torn copy).
__attribute__((format(printf, 3, 0))) inline void didv(Block &b, uint32_t slot, const char *fmt, va_list ap)
{
  SlotWords &w = b.slots[slot];
  __atomic_add_fetch(&w.didSeq, 1u, __ATOMIC_ACQ_REL);
  char text[kDidBytes];
  vsnprintf(text, sizeof text, fmt, ap);
  for (unsigned i = 0; i < kDidBytes; ++i) __atomic_store_n(&w.did[i], text[i], __ATOMIC_RELAXED);
  __atomic_add_fetch(&w.didSeq, 1u, __ATOMIC_ACQ_REL);
}
inline void did(Block &b, uint32_t slot, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
inline void did(Block &b, uint32_t slot, const char *fmt, ...)
{
  va_list ap;
  va_start(ap, fmt);
  didv(b, slot, fmt, ap);
  va_end(ap);
}
inline bool readDid(const Block &b, uint32_t slot, char *out, unsigned n)
{
  const SlotWords &w = b.slots[slot];
  for (int tries = 0; tries < 4; ++tries) {
    const uint32_t s0 = __atomic_load_n(&w.didSeq, __ATOMIC_ACQUIRE);
    if (s0 & 1u) continue;
    for (unsigned i = 0; i < n && i < kDidBytes; ++i) out[i] = __atomic_load_n(&w.did[i], __ATOMIC_RELAXED);
    if (n) out[(n < kDidBytes ? n : kDidBytes) - 1] = 0;
    if (__atomic_load_n(&w.didSeq, __ATOMIC_ACQUIRE) == s0) return true;
  }
  if (n) out[0] = 0;
  return false;
}

// ---- the state line (machdep.piano_dark_idle_state) ----------------------------------------------------------------------------

inline void appendf(char *text, size_t cap, size_t &n, const char *fmt, ...) __attribute__((format(printf, 4, 5)));
inline void appendf(char *text, size_t cap, size_t &n, const char *fmt, ...)
{
  if (n >= cap) return;
  va_list ap;
  va_start(ap, fmt);
  const int k = vsnprintf(text + n, cap - n, fmt, ap);
  va_end(ap);
  if (k > 0) n += size_t(k);
  if (n >= cap) n = cap - 1;
}

// One line: the mask and the display; per bit armed / active / transitions / age of the last change; per registered slot its phase,
// counters, value, lit latency and its own words. Returns the length (text is always terminated).
inline size_t stateLine(const Block &b, uint64_t nowMs, char *text, size_t cap)
{
  size_t n = 0;
  if (!cap) return 0;
  text[0] = 0;
  const uint32_t mask = load(b.mask), dark = load(b.dark);
  const uint64_t since = load64(b.darkSinceMs);
  appendf(text, cap, n, "mask=%u display=%s dark_ms=%llu darks=%u lits=%u lit_gen=%u lit_waits=%u lit_timeouts=%u last_lit_wait_us=%u "
          "max_lit_wait_us=%u last_timeout_slots=%#x", mask, dark ? "dark" : "lit",
          (unsigned long long)(dark && since && nowMs >= since ? nowMs - since : 0), load(b.darks), load(b.lits), load(b.litGen),
          load(b.litWaits), load(b.litTimeouts), load(b.lastLitWaitUs), load(b.maxLitWaitUs), load(b.lastTimeoutSlots));
  for (unsigned i = 0; i < kBits; ++i) {
    const uint32_t bit = 1u << i;
    const uint64_t at = load64(b.bitChangeMs[i]);
    appendf(text, cap, n, " bit%u_%s=armed:%u,active:%u,transitions:%u,last_change_ms_ago:%lld", i, bitName(bit), (mask & bit) ? 1u : 0u,
            (mask & bit) && dark ? 1u : 0u, load(b.bitTransitions[i]), at ? (long long)(nowMs - at) : -1ll);
  }
  for (uint32_t s = 0; s < kSlots; ++s) {
    const SlotWords &w = b.slots[s];
    if (!load(w.registered)) {
      appendf(text, cap, n, " %s=absent", slotName(s));
      continue;
    }
    char said[kDidBytes];
    readDid(b, s, said, sizeof said);
    const uint64_t at = load64(w.lastChangeMs);
    appendf(text, cap, n, " %s=%s,enters:%u,returns:%u,aborts:%u,value:%u,last_lit_us:%u,max_lit_us:%u,late:%u,changed_ms_ago:%lld,did:\"%s\"",
            slotName(s), phaseName(load(w.phase)), load(w.enters), load(w.returns), load(w.aborts), load(w.value), load(w.lastLitUs),
            load(w.maxLitUs), load(w.lateLit), at ? (long long)(nowMs - at) : -1ll, said);
  }
  return n;
}

// ---- the drivers' numbers (each driver's branch, in one place for the host test) ------------------------------------------------

// PianoThermal: the governor tick while dark and cool (only at the base poll tier: warm, clock and fast tiers keep theirs).
inline uint32_t cpuTickMs(uint32_t litMs, bool dark, bool baseTier) { return dark && baseTier && litMs < kCpuTickMs ? kCpuTickMs : litMs; }
inline uint32_t cpuFwCheckMs(uint32_t litMs, bool dark) { return dark && litMs < kCpuFwCheckMs ? kCpuFwCheckMs : litMs; }
// PianoPower's ADSP thread: its steady slice while dark, when no reply is pending (replyMs == the steady 20 ms) and nothing moved for
// kAdspQuietMs. A pending reply (1 ms) or a live stream keeps the lit slice.
inline uint32_t adspSliceMs(uint32_t litSliceMs, uint32_t steadyMs, bool dark, uint64_t nowMs, uint64_t lastEventMs)
{
  if (!dark || litSliceMs != steadyMs) return litSliceMs;
  if (lastEventMs && nowMs >= lastEventMs && nowMs - lastEventMs < kAdspQuietMs) return litSliceMs;
  return kAdspSliceMs;
}
// PianoPower's policy thread: its floor (200 ms lit) while dark.
inline uint32_t chargerFloorMs(uint32_t litMs, bool dark) { return dark && litMs < kChargerMs ? kChargerMs : litMs; }
// PianoInput: the dark idle period (piano-input-dark wins when it is set).
inline uint32_t powerKeyDarkMs(uint32_t inputDarkArg, bool dark) { return inputDarkArg ? inputDarkArg : dark ? kPowerKeyMs : 0u; }
// Wi-Fi / Bluetooth: the back-off cap in force (the user's switch, raised to the dark cap while dark; the user's larger cap stays).
inline uint32_t backoffMs(uint32_t userMs, bool dark, uint32_t darkMs) { return dark && userMs < darkMs ? darkMs : userMs; }

}  // namespace pianodark

#endif
