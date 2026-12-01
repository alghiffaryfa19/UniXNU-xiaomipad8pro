// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host test of PianoRscIrq.h's wait decision (K11 #7): the shared TCS-done wake (SPI 5) between an RSC transaction's
// polls. voteLocked's new shape runs the reads, then per round either waits one 10 ms slice of the wake word (the line
// live, piano-rsc-irq on, the reader's guard not dead) or keeps the 1 ms sleep, with the transaction's ~100 ms bound
// kept in milliseconds; a completion the wake delivered resets the reader's miss guard, one completed with no wake
// counts a miss, three in a row retire the line for the reader. Its cases:
//   pianoRscWaitStep slices and gates (arg off, line off, guard dead, budget boundaries, the remaining-ms cap);
//   the miss rule (delivered resets the run, three no-wake completions set dead, dead keeps the sleeps);
//   a full wait loop: the wake at the completion spends 1 slice; a dead line spends 1 ms per round, ~100 of them.
//   c++ -std=c++20 -Wall -Wextra -Werror -I ../../include rsc_irq_host.cpp -o /tmp/rsc_irq_host && /tmp/rsc_irq_host
#include <PianoRscIrq.h>
#include <cstdio>
#include <cstdint>

static int failures = 0;
#define CHECK(c) do { if (!(c)) { std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++failures; } } while (0)

int main()
{
  // The step's gating.
  uint32_t slice = 99;
  CHECK(!pianoRscWaitStep(0, 0, 10, 100, &slice) && slice == 99);   // no line: the sleep, nothing written
  CHECK(!pianoRscWaitStep(1, 1, 10, 100, &slice));                  // the reader's guard is dead: the sleep
  CHECK(!pianoRscWaitStep(1, 0, 10, 0, &slice));                    // no budget left
  CHECK(pianoRscWaitStep(1, 0, 10, 100, &slice) && slice == 10);    // the slice
  CHECK(pianoRscWaitStep(1, 0, 10, 7, &slice) && slice == 7);       // the last slice is the remainder
  CHECK(pianoRscWaitStep(1, 0, 10, 1, &slice) && slice == 1);

  // The miss rule.
  PianoRscGuard g = {};
  CHECK(!g.dead && !g.run);
  pianoRscDelivered(&g);
  CHECK(!g.dead && !g.run);
  CHECK(!pianoRscMissed(&g, 3) && g.run == 1 && g.total == 1);
  pianoRscDelivered(&g);                                            // a delivered completion resets the run
  CHECK(!pianoRscMissed(&g, 3) && g.run == 1 && g.total == 2);
  CHECK(!pianoRscMissed(&g, 3) && g.run == 2 && !g.dead);
  CHECK(pianoRscMissed(&g, 3) && g.dead);                           // three in a row: the reader polls from then on
  pianoRscDelivered(&g);                                            // a delivered wake resets the run only — dead keeps
  CHECK(g.dead && !g.run);                                          // the reader on its polls (MissGuard's rule)

  // A full loop in voteLocked's new shape: the hardware completes at 5 ms; the wake word moves then (or never). One
  // guard runs through the whole sequence, as a driver's does across its transactions.
  struct Run {
    uint32_t doneAtMs;
    bool wakeWorks;
  };
  const auto run = [](const Run &r, bool argOn, bool lineLive, PianoRscGuard &guard) {
    int woke = 0;
    unsigned waited = 0;
    bool done = false;
    for (;;) {
      done = waited >= r.doneAtMs;                    // the status read: the bit sets at doneAtMs
      if (done || waited >= 100) break;
      uint32_t slice = 0;
      if (pianoRscWaitStep(argOn && lineLive && !guard.dead, guard.dead, 10, 100 - waited, &slice)) {
        if (r.wakeWorks && waited + slice >= r.doneAtMs) {   // the handler kicked at the completion: the wait wakes
          woke = 1;
        }
        waited += slice;
      } else {
        ++waited;                                       // the 1 ms sleep
      }
    }
    if (done && argOn && lineLive) {
      if (woke) pianoRscDelivered(&guard);
      else pianoRscMissed(&guard, 3);
    }
    struct Out { unsigned waited; int woke; bool dead; };
    return Out{waited, woke, guard.dead != 0};
  };

  // The line works: one 10 ms slice covers the completion at 5 ms (the old path spent five 1 ms sleeps), the wake
  // delivered it (the guard keeps trusting).
  PianoRscGuard aGuard = {};
  const auto a = run({5, true}, 1, true, aGuard);
  CHECK(a.woke && a.waited == 10 && !a.dead);
  // The line looks live but never wakes: the transaction still completes through the status polls (10 ms slices),
  // each no-wake completion counts a miss; the third retires the reader for the boot.
  PianoRscGuard bGuard = {};
  const auto b1 = run({5, false}, 1, true, bGuard);
  CHECK(!b1.woke && b1.waited == 10 && !b1.dead);
  const auto b2 = run({5, false}, 1, true, bGuard);
  CHECK(!b2.woke && !b2.dead);
  const auto b3 = run({5, false}, 1, true, bGuard);
  CHECK(!b3.woke && b3.dead);
  // The reader retired: the 1 ms sleeps return (the completion is seen at 5 ms again), nothing is counted any more.
  const auto b4 = run({5, false}, 1, true, bGuard);
  CHECK(b4.waited == 5 && !b4.woke && b4.dead);
  // piano-rsc-irq=0 (or no line): exactly the old path, no accounting.
  PianoRscGuard cGuard = {};
  const auto c = run({5, true}, 0, false, cGuard);
  CHECK(c.waited == 5 && !c.woke && !c.dead);

  if (failures) std::printf("rsc_irq_host (PianoRscIrq): %d check(s) FAILED\n", failures);
  else std::printf("rsc_irq_host (PianoRscIrq): all checks passed\n");
  return failures ? 1 : 0;
}
