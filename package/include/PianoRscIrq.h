// SPDX-License-Identifier: GPL-2.0-or-later
// The apps RSC DRV-2 TCS-done interrupt, shared by the KC's DRV-2 users (K11 #7, 2026-12-01 event audit ranks 6-7).
//
// Facts (out/inputs/piano-boot.dtb, node rsc@16500000): compatible qcom,rpmh-rsc, label apps_rsc; reg drv-0/drv-1/drv-2 at
// 0x16500000/0x16510000/0x16520000, 0x10000 each; interrupts = <0 3 4> <0 4 4> <0 5 4> (GIC SPI 3/4/5, level high — one per
// DRV); qcom,drv-id = 2 (the HLOS's DRV is drv-2); qcom,tcs-offset 0xd00 (IRQ_ENABLE +0, IRQ_STATUS +4, IRQ_CLEAR +8 of the
// TCS block); qcom,tcs-config lists the ACTIVE TCSes first (3: TCS 0..2, then sleep, then wake). A transaction's completion
// sets its TCS's IRQ_STATUS bit — every driver here arms that bit before the trigger and one of them (Sm8750Rpmh.c's
// RpmhIrqOnly, PianoRpmhIrqOnly.h's rule) makes the bit the completion itself; Linux's rpmh-rsc ISR (tcs_tx_done,
// rpmh-rsc.c:440) clears the fired bits in IRQ_CLEAR and wakes whoever waits. Until this file, nobody attached the line and
// every DRV-2 user polled the bit on its own clock (PianoAdsp and PianoKeyboard 1 ms sleeps, VideoRpmh/CameraRpmh 1 ms,
// PianoWifi/BtRpmh 10 us busy waits under their no-sleep rule, Sm8750Rpmh.c its delay callback).
//
// Shape: the first DRV-2 user to start wins the owner word (defined once in PianoA830/board/PianoA830.cpp with the
// other shared words), maps DRV-2 and attaches SPI 5 through PianoIrq.h's SpiLine (storm guard). The handler
// kicks a shared wake word for the fired TCSes and MASKS them (IRQ_ENABLE, their IRQ_STATUS bits stay set): the readers
// that still poll the bit (PianoWifi, BtRpmh, Sm8750Rpmh.c, VideoRpmh — its transaction masks its TCS's own bit) keep
// working, and a reader that reclaims a finished TCS
// clears the bit before it restores IRQ_ENABLE, so the line stays low. Should this DRV-2 not gate its line on IRQ_ENABLE,
// the handler re-enters with the fired bits already masked; 16 of those entries turn the line off at the distributor (SpiLine's guard) and
// state goes 2: every reader polls from then on. piano-rsc-irq=0 (each reader reads it once at start) keeps its poll.
// The readers that sleep today (PianoAdsp, PianoKeyboard, CameraRpmh) wait on the wake word in bounded slices
// instead of their 1 ms sleeps; the no-sleep users (P17, docs/drivers/wifi.md §10.22: a holder that slept under the DRV-2
// lock kept PianoA830 out for 2 s), Sm8750Rpmh.c (a delay callback, not a sleep) and VideoRpmh keep their polls.
// Host tests: the wait decision (pianoRscWaitStep) and the miss rule (pianoRscMissed/pianoRscDelivered) run without the
// kernel (PianoPower/tests/rsc_irq_host.cpp); the completion rule itself is PianoRpmhIrqOnly.h's, tested by all five copies.
#ifndef PIANO_RSC_IRQ_H
#define PIANO_RSC_IRQ_H

#include <stdint.h>

#define PIANO_RSC_IRQ_ARG "piano-rsc-irq"

// A reader's record of completions nobody woke it for: a wake resets the run (pianoRscDelivered), a transaction that
// completed without one counts a miss; `limit` misses in a row send the reader back to its own poll (dead, for the
// boot: pianoRscDelivered resets the run, never dead — PianoIrq.h's MissGuard rule), standalone so a driver needs no
// PianoIrq.h for it.
typedef struct PianoRscGuard {
  uint32_t run, total;
  uint8_t dead;
} PianoRscGuard;

static inline void pianoRscDelivered(PianoRscGuard *g) { g->run = 0; }
static inline int pianoRscMissed(PianoRscGuard *g, uint32_t limit)
{
  ++g->total;
  if (++g->run >= limit) g->dead = 1;
  return g->dead;
}

// One round's wait decision, after the reader polled its status and it is still not done. irqLive: the shared line is up
// (pianorsc::live()) and this reader's piano-rsc-irq is on; guardDead: this reader's misses sent it back to its poll.
// Returns 1 with *waitMs set (wait on the wake word, then poll the status again), 0 to keep the driver's own sleep.
static inline int pianoRscWaitStep(int irqLive, int guardDead, uint32_t sliceMs, uint32_t remainingMs, uint32_t *waitMs)
{
  if (!irqLive || guardDead || !remainingMs) return 0;
  *waitMs = sliceMs < remainingMs ? sliceMs : remainingMs;
  return 1;
}

#ifdef KERNEL
#include <libkern/libkern.h>
#include <pexpert/pexpert.h>
#include "../common/PianoIrq.h"

extern "C" {
// The words every DRV-2 user of the collection shares — declared here, DEFINED once in PianoA830/board/PianoA830.cpp
// (the same place keeps piano_mm_votes_owner, the SPMI lock's word and the GCC vote's; every reader's kext already
// names PianoA830 as a library, so the KC link resolves them the way sm8750_rpmh_drv2_owner resolves).
extern volatile uint32_t piano_rsc_irq_owner;   // 0 free, else the owner's tag
extern volatile uint32_t piano_rsc_irq_state;   // 0 nobody yet, 1 live, 2 off (storm or attach refused)
extern volatile uint32_t piano_rsc_irq_gen;     // the wake word: +1 per handled completion (any context)
}

namespace pianorsc {
namespace {

// DRV-2 of DT rsc@16500000 (qcom,drv-id 2) and its TCS block's interrupt registers.
constexpr uint64_t kRscDrv2 = 0x16520000, kRscBytes = 0x10000;
constexpr uint32_t kTcsBlock = 0xd00, kIrqEnable = kTcsBlock + 0, kIrqStatus = kTcsBlock + 4, kIrqClear = kTcsBlock + 8;
constexpr uint32_t kSpiRscDrv2 = 5;          // the interrupts' third entry (drv-0's is SPI 3, drv-1's SPI 4)
constexpr uint32_t kOwnerTag = 0x52736349;   // 'RscI'
constexpr unsigned kRepeatStrays = 16;       // same status re-entering: the line does not gate on IRQ_ENABLE here

struct Line {
  pianoirq::SpiLine spi{};
  uintptr_t va = 0;
  uint32_t repeats = 0;   // re-entries whose fired bits were already masked (the line does not gate on the enables)

  uint32_t rd(uint32_t off) const
  {
    uint32_t v;
    __asm__ volatile("ldr %w0, [%1]" : "=r"(v) : "r"(va + off) : "memory");
    return v;
  }
  void wr(uint32_t off, uint32_t v) { __asm__ volatile("str %w0, [%1]" ::"r"(v), "r"(va + off) : "memory"); }
};

inline Line &line()
{
  static Line l;   // per-TU; only the owning TU's spi is ever attached, and its handler runs
  return l;
}

inline bool argOn()
{
  static int cached = -1;
  if (cached < 0) {
    uint32_t v = 1;
    if (!PE_parse_boot_argn(PIANO_RSC_IRQ_ARG, &v, sizeof v)) v = 1;
    cached = v ? 1 : 0;
  }
  return cached;
}

// Primary interrupt context. The fired TCSes' IRQ_STATUS bits stay set for the readers that poll them; the reclaim
// clears a TCS's bit before its owner restores IRQ_ENABLE, so the masked line never rises again for it. A re-entry
// whose fired bits are already masked means the line did not gate on the enables: 16 of those in a row turn the line
// off at the distributor (state 2, everyone polls). A genuine completion always finds its TCS's enable set (every
// transaction arms its bit before the trigger), so those restart the count — consecutive completions of the same TCS
// are normal here (the DRV-2 lock serializes the users).
inline void handler(void *)
{
  Line &l = line();
  const uint32_t status = l.rd(kIrqStatus);
  if (!status) {
    if (l.spi.stray()) {   // a storm of entries with nothing to deassert: off at the distributor, everyone polls
      __atomic_store_n(&piano_rsc_irq_state, 2u, __ATOMIC_RELEASE);
      pianoirq::kick(&piano_rsc_irq_gen);   // wake the waiters so they fall back at once
    }
    return;
  }
  const uint32_t enable = l.rd(kIrqEnable);
  if (!(enable & status) && ++l.repeats >= kRepeatStrays) {
    __atomic_store_n(&piano_rsc_irq_state, 2u, __ATOMIC_RELEASE);
    l.spi.disable();
    pianoirq::kick(&piano_rsc_irq_gen);
    return;
  }
  if (enable & status) l.repeats = 0;
  l.wr(kIrqEnable, enable & ~status);
  pianoirq::dsb();
  pianoirq::kick(&piano_rsc_irq_gen);
}

// The reader side (any TU, any sleeping thread).
inline bool live() { return argOn() && __atomic_load_n(&piano_rsc_irq_state, __ATOMIC_ACQUIRE) == 1; }

// Once per reader at start. The first caller with the argument on wins the owner word and attaches; the others' live()
// follows the shared state. False (keep the poll): the argument is off, the attach failed, or another owner is still
// mid-attach after 2 s.
inline bool ensure(const char *who)
{
  static int tried = 0;
  if (tried) return live();
  tried = 1;
  if (!argOn()) return false;
  for (unsigned attempt = 0; attempt < 200; ++attempt) {
    if (__atomic_load_n(&piano_rsc_irq_state, __ATOMIC_ACQUIRE)) return live();
    uint32_t expected = 0;
    if (__atomic_compare_exchange_n(&piano_rsc_irq_owner, &expected, kOwnerTag, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
      Line &l = line();
      l.va = pianoirq::mapDevice(kRscDrv2, kRscBytes);
      IOReturn r = l.va ? l.spi.attach(pianoirq::intid(kSpiRscDrv2), false, handler, nullptr) : kIOReturnNoMemory;
      // ArmCpu may still be bringing up the GIC. Keep ownership while it becomes ready.
      for (unsigned t = 0; r == kIOReturnNotReady && ++t < 200;) {
        IOSleep(10);
        r = l.spi.attach(pianoirq::intid(kSpiRscDrv2), false, handler, nullptr);
      }
      const bool up = r == kIOReturnSuccess;
      __atomic_store_n(&piano_rsc_irq_state, up ? 1u : 2u, __ATOMIC_RELEASE);
      IOLog("piano-rsc: %s %s the apps RSC DRV-2 done line (SPI %u, INTID %u, level): %#x; the TCS pollers wait%s\n", who,
            up ? "attached" : "did NOT attach", kSpiRscDrv2, pianoirq::intid(kSpiRscDrv2), r, up ? "" : ": they poll");
      return up;
    }
    IOSleep(10);
  }
  return live();
}

inline uint32_t now() { return __atomic_load_n(&piano_rsc_irq_gen, __ATOMIC_ACQUIRE); }
inline bool wait(uint32_t seen, uint32_t ms) { return pianoirq::waitFor(&piano_rsc_irq_gen, seen, ms); }
inline uint64_t entries() { return line().spi.count(); }

}  // namespace
}  // namespace pianorsc
#endif  // KERNEL

#endif
