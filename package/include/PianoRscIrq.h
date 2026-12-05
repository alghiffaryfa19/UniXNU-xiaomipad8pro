// SPDX-License-Identifier: GPL-2.0-or-later
// Apps RSC DRV-2, level-high SPI 5 (INTID 37). The sleeping clients below
// use a shared wake generation. Their TCS completion and reclaim rules still
// apply when delivery is unavailable. See PianoA830/board/PianoRscIrq.cpp.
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
#include "../common/PianoIrq.h"

extern "C" {
void piano_rsc_irq_start();
bool piano_rsc_irq_arm(uint32_t bit);
void piano_rsc_irq_disarm();
void piano_rsc_irq_finish(uint32_t completed);
extern uint32_t piano_rsc_irq_state;
extern volatile uint32_t piano_rsc_irq_gen;
}

namespace pianorsc {
namespace {

inline bool live() { return __atomic_load_n(&piano_rsc_irq_state, __ATOMIC_ACQUIRE) == 1; }
inline uint32_t now() { return pianoirq::generation(&piano_rsc_irq_gen); }
inline bool wait(uint32_t seen, uint32_t ms) { return pianoirq::waitFor(&piano_rsc_irq_gen, seen, ms); }
inline uint64_t entries() { return armcpu_spi_count(pianoirq::intid(5)); }

}  // namespace
}  // namespace pianorsc
#endif  // KERNEL

#endif
