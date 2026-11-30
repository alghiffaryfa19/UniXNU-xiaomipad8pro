// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host test of PianoAdsp's RSC completion rule (GH6 a). PianoAdsp.cpp's voteLocked polls its two lcx/lmx commands every
// millisecond for at most 100 ms and judges completion only through PianoRpmhIrqOnly.h's pianoRpmhDone — the TCS's own
// IRQ_STATUS bit, with piano-rpmh-irq-only (read once at start into gRpmhIrqOnly in piano_adsp_start) keeping the old OR
// with both CMD_STATUS words completed at 0 — and logs the timeout's irq_status/cmd_status once. voteLocked itself runs
// under the kext's IOKit globals (gRsc, rscRead, IOSleep), so this suite pins the rule inside voteLocked's exact poll
// shape (its reads each poll — the TCS's IRQ_STATUS bit and the two CMD_STATUS words at cmd_data+4 — its 1 ms steps
// against the 100-iteration deadline, its break condition, which under the old rule was the AND of all three). Its cases:
//   a stale CMD_STATUS (both commands read kCmdCompleted, the IRQ bit clear) is not completion — the deadline runs out;
//   an IRQ bit that sets completes at once;
//   the old side of the A/B (irq-only 0) takes the stale word at the first poll, as before.
//   c++ -std=c++20 -Wall -Wextra -Werror -I ../../include rpmh_irq_only_host.cpp -o /tmp/rpmh_irq_only_host && /tmp/rpmh_irq_only_host
#include <PianoRpmhIrqOnly.h>
#include <cstdio>
#include <cstdint>

static int failures = 0;
#define CHECK(c) do { if (!(c)) { std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++failures; } } while (0)

namespace pianoadsp_model {
constexpr uint32_t kCmdCompleted = 1u << 16;

// What the hardware model answers on poll `waited` (voteLocked counts its 1 ms sleeps in `waited`).
struct Model {
  uint32_t (*irqBit)(unsigned waited) = nullptr;         // the TCS's bit of IRQ_STATUS, as read
  void (*cmdStatus)(unsigned waited, uint32_t *s0, uint32_t *s1) = nullptr;
};

// One run of the poll: returns voteLocked's completed, `waited` the polls spent, `irqAt`/`s0At`/`s1At` the last poll's
// reads (what the timeout line prints).
static bool poll(const Model &m, uint32_t irqOnly, unsigned *waited, uint32_t *irqAt, uint32_t *s0At, uint32_t *s1At)
{
  uint32_t irq = 0, s0 = 0, s1 = 0;
  unsigned w = 0;
  for (;; ++w) {
    irq = m.irqBit(w);
    m.cmdStatus(w, &s0, &s1);
    if ((irqOnly ? irq : (irq && (s0 & kCmdCompleted) && (s1 & kCmdCompleted))) || w >= 100) break;
    // IOSleep(1)
  }
  *waited = w;
  *irqAt = irq;
  *s0At = s0;
  *s1At = s1;
  return pianoRpmhDone(irqOnly, irq, s0 & s1 & kCmdCompleted, kCmdCompleted);
}
}  // namespace pianoadsp_model

int main()
{
  using namespace pianoadsp_model;

  // A stale CMD_STATUS: from the first poll both commands read completed, the IRQ bit stays clear (GH6 a's stale word an
  // earlier request left behind, which our copies never clear).
  Model stale;
  stale.irqBit = [](unsigned) { return 0u; };
  stale.cmdStatus = [](unsigned, uint32_t *s0, uint32_t *s1) { *s0 = *s1 = kCmdCompleted; };
  unsigned waited = 0;
  uint32_t irq = 0x5a, s0 = 0, s1 = 0;
  CHECK(!poll(stale, 1, &waited, &irq, &s0, &s1));                     // irq-only: never completed
  CHECK(waited == 100 && irq == 0 && s0 == kCmdCompleted && s1 == kCmdCompleted);   // the deadline, the log's evidence
  waited = 0;
  CHECK(poll(stale, 0, &waited, &irq, &s0, &s1));                      // the old OR rule completes on the word...
  CHECK(waited == 100 && !irq);   // ...but only at the deadline: its break still wanted the IRQ bit AND the words

  // An IRQ bit that sets at wait 4: completion then (the old rule's break also needed the words here, and had them).
  Model irqSet;
  irqSet.irqBit = [](unsigned w) { return w >= 4 ? (1u << 2) : 0u; };
  irqSet.cmdStatus = [](unsigned w, uint32_t *s0, uint32_t *s1) {
    *s0 = *s1 = w >= 6 ? kCmdCompleted : 0u;
  };
  waited = 0;
  CHECK(poll(irqSet, 1, &waited, &irq, &s0, &s1) && waited == 4 && irq == (1u << 2) && s0 == 0);
  waited = 0;
  CHECK(poll(irqSet, 0, &waited, &irq, &s0, &s1) && waited == 6);      // the old rule waits for the words too

  // Nothing completes: the timeout path (completed false at the deadline, -60 back in voteLocked's caller).
  Model never;
  never.irqBit = [](unsigned) { return 0u; };
  never.cmdStatus = [](unsigned, uint32_t *s0, uint32_t *s1) { *s0 = *s1 = 0u; };
  waited = 0;
  CHECK(!poll(never, 1, &waited, &irq, &s0, &s1) && waited == 100);
  CHECK(!poll(never, 0, &waited, &irq, &s0, &s1) && waited == 100);    // the old rule needs the word too

  // The rule itself, both sides (what gRpmhIrqOnly carries into voteLocked's call).
  CHECK(pianoRpmhDone(1, 0, kCmdCompleted, kCmdCompleted) == 0);
  CHECK(pianoRpmhDone(1, 4, 0, kCmdCompleted) != 0);
  CHECK(pianoRpmhDone(0, 0, kCmdCompleted, kCmdCompleted) != 0);
  CHECK(pianoRpmhDone(0, 0, 0, kCmdCompleted) == 0);

  if (failures) std::printf("rpmh_irq_only_host (PianoAdsp): %d check(s) FAILED\n", failures);
  else std::printf("rpmh_irq_only_host (PianoAdsp): all checks passed\n");
  return failures ? 1 : 0;
}
