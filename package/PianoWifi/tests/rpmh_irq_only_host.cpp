// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host test of PianoWifi's RSC completion rule (GH6 a). PianoWifi.cpp's tcsLocked judges a transaction complete only through
// PianoRpmhIrqOnly.h's pianoRpmhDone — the TCS's own IRQ_STATUS bit, with piano-rpmh-irq-only (read once at start into
// gRpmhIrqOnly) keeping the old OR with every command's CMD_STATUS completed at 0 — and rpmhSend logs the timeout's
// irq_status/cmd_status once. tcsLocked itself runs under the kext's IOKit globals (gRsc, rscRd, IODelay), so this suite
// pins the rule inside tcsLocked's exact poll shape (its reads each poll — the TCS's IRQ_STATUS bit, every command's
// CMD_STATUS at cmd_data+4 — its IODelay(kTcsPollUs) steps against the 100 ms clock of nowUs(), and the out.irq/out.status
// the timeout log prints). Its cases:
//   a stale CMD_STATUS (every command reads kCmdCompleted, the IRQ bit clear) is not completion however long it polls —
//     the deadline runs out, the TCS is left; an IRQ bit that sets completes at once (and the stale word is ignored);
//   nothing completing runs to the deadline (the timeout path, -60);
//   the old side of the A/B (irq-only 0) takes the stale word at the first poll, as before.
//   c++ -std=c++20 -Wall -Wextra -Werror -I ../../include rpmh_irq_only_host.cpp -o /tmp/rpmh_irq_only_host && /tmp/rpmh_irq_only_host
#include <PianoRpmhIrqOnly.h>
#include <cstdio>
#include <cstdint>

static int failures = 0;
#define CHECK(c) do { if (!(c)) { std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++failures; } } while (0)

namespace pianowifi_model {
constexpr uint32_t kCmdCompleted = 1u << 16;
constexpr unsigned kTcsPollUs = 10, kTcsDeadlineUs = 100000;

// What the hardware model answers on poll `p`; `p` counts the polls from 0 (one IODelay step before each read, as
// tcsLocked's loop does its first read after the trigger).
struct Model {
  unsigned count = 1;
  uint32_t (*irqBit)(unsigned p) = nullptr;               // the TCS's bit of IRQ_STATUS, as read
  void (*cmdStatus)(unsigned p, uint32_t *out) = nullptr; // each command's CMD_STATUS, as read
};

// One run of the poll: returns tcsLocked's out.done; `waitedUs` the clock spent, `irq`/`status` what the last poll read
// (what rpmhSend's timeout line prints).
static bool poll(const Model &m, uint32_t irqOnly, unsigned *waitedUs, uint32_t *irq, uint32_t *status)
{
  for (unsigned p = 0;; ++p) {
    uint32_t all = kCmdCompleted;
    *irq = m.irqBit(p);
    m.cmdStatus(p, status);
    for (unsigned c = 0; c < m.count; ++c) all &= status[c];
    const bool done = pianoRpmhDone(irqOnly, *irq, all, kCmdCompleted);
    if (done || *waitedUs >= kTcsDeadlineUs) return done;
    *waitedUs += kTcsPollUs;   // IODelay(kTcsPollUs)
  }
}
}  // namespace pianowifi_model

int main()
{
  using namespace pianowifi_model;

  // A stale CMD_STATUS: from the first poll every command reads completed, the IRQ bit stays clear (the model of GH6 a's
  // stale word an earlier request left behind, which our copies never clear).
  Model stale;
  stale.count = 2;
  stale.irqBit = [](unsigned) { return 0u; };
  stale.cmdStatus = [](unsigned, uint32_t *out) { out[0] = out[1] = out[2] = kCmdCompleted; };
  unsigned waitedUs = 0;
  uint32_t irq = 0x5a, status[3] = {};
  CHECK(!poll(stale, 1, &waitedUs, &irq, status));                       // irq-only: never completed
  CHECK(waitedUs == kTcsDeadlineUs && irq == 0 && status[0] == kCmdCompleted);   // the whole deadline, the log's evidence
  waitedUs = 0;
  CHECK(poll(stale, 0, &waitedUs, &irq, status));                        // the old OR rule takes it at the first poll
  CHECK(waitedUs == 0);

  // An IRQ bit that sets at poll 3: completion then, the stale-ish CMD_STATUS never waited for.
  Model irqSet;
  irqSet.count = 1;
  irqSet.irqBit = [](unsigned p) { return p >= 3 ? (1u << 1) : 0u; };
  irqSet.cmdStatus = [](unsigned p, uint32_t *out) { out[0] = out[1] = out[2] = p >= 5 ? kCmdCompleted : 0u; };
  waitedUs = 0;
  CHECK(poll(irqSet, 1, &waitedUs, &irq, status) && waitedUs == 3 * kTcsPollUs && irq == (1u << 1));
  waitedUs = 0;
  CHECK(poll(irqSet, 0, &waitedUs, &irq, status) && waitedUs == 3 * kTcsPollUs);   // the old rule agrees here

  // Nothing completes: the timeout path (out.done false at the deadline, -60 back in tcsLocked's caller).
  Model never;
  never.irqBit = [](unsigned) { return 0u; };
  never.cmdStatus = [](unsigned, uint32_t *out) { out[0] = out[1] = out[2] = 0u; };
  waitedUs = 0;
  CHECK(!poll(never, 1, &waitedUs, &irq, status) && waitedUs == kTcsDeadlineUs);
  CHECK(!poll(never, 0, &waitedUs, &irq, status) && waitedUs == kTcsDeadlineUs);   // the old rule needs the word too

  // The rule itself, both sides (what Rsc.irqOnly / gRpmhIrqOnly carry into tcsLocked's call).
  CHECK(pianoRpmhDone(1, 0, kCmdCompleted, kCmdCompleted) == 0);
  CHECK(pianoRpmhDone(1, 2, 0, kCmdCompleted) != 0);
  CHECK(pianoRpmhDone(0, 0, kCmdCompleted, kCmdCompleted) != 0);
  CHECK(pianoRpmhDone(0, 0, kCmdCompleted ^ (1u << 8), kCmdCompleted) == 0);

  if (failures) std::printf("rpmh_irq_only_host (PianoWifi): %d check(s) FAILED\n", failures);
  else std::printf("rpmh_irq_only_host (PianoWifi): all checks passed\n");
  return failures ? 1 : 0;
}
