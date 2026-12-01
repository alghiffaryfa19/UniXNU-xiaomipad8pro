// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host test of the MSI wake (P0 K11 #3, WifiMsix.h + the ring words WifiCe.h/WifiDp.h program with): the receiver's
// register layout and the vector decode; the ring words' fields against ath12k's encodings; the probe that ends live or in
// the polled fallback; the ladder's slice model on a fake MSI-X dispatch (a completion replayed as an interrupt wakes the
// ladder inside its slice; the poll interval is not slept while live; a queued frame's kick wakes at once); the miss run
// that falls back and the interrupt that resets it; the strays; and the rings written without the wake keep their
// registers at zero (piano-wifi-msix=0 is the polled path of before).
//   c++ -std=c++20 -Wall -Wextra -Werror -I.. -I../../include msix_host.cpp
#include "WifiMsix.h"
#include "WifiCe.h"
#include <cstdio>
#include <utility>
#include <vector>

static int failures;
#define CHECK(c) do { if (!(c)) { std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++failures; } } while (0)

namespace {

// ---- the receiver's layout and the vector decode ----
void receiverFacts()
{
  CHECK(pianowifi::kMsiRxAddrLo == 0x820 && pianowifi::kMsiRxAddrHi == 0x824);
  CHECK(pianowifi::kMsiRxIntrEnable(0) == 0x828 && pianowifi::kMsiRxIntrMask(0) == 0x82c &&
        pianowifi::kMsiRxIntrStatus(0) == 0x830);
  CHECK(pianowifi::kMsiRxIntrStatus(1) == 0x83c);   // the 12-byte group stride
  CHECK(pianowifi::kMsixTargetAddr == pianowifi::kConfig);
  for (uint32_t data = 0; data < 256; ++data) {
    CHECK(pianowifi::kMsixVecCtrl(data) == data / 32u);
    CHECK(pianowifi::kMsixVecBit(data) == data % 32u);
  }
  CHECK(pianowifi::kMsixVecData(pianowifi::kMsixVecCe) == 3);
  CHECK(pianowifi::kSpiPcie0Msi0 == 141);
}

// ---- the ring words: the fields ath12k programs, as this driver's users meet them ----
void ringWords()
{
  using namespace pianowifi;
  // A copy-engine status ring (the chip produces): the "other" mitigation, the timer in as microseconds / 8.
  const MsixRingWords status = msixRingFor(false, kMsixVecCe, 4);
  CHECK(status.baseLo == uint32_t(kMsixTargetAddr));
  CHECK(status.baseHi == (((kMsixTargetAddr >> 32) & 0xffu) | kRingMsiEnable));
  CHECK(status.data == kMsixVecCe);
  CHECK(status.intSetup == (((kMsixTmrOtherUs / kRingDstTmrDiv) << kRingIntTmrShift) | (4u * kMsixBatchOtherEntries)));
  // A copy-engine source ring (the host produces): the same "other" user, timer in as microseconds.
  const MsixRingWords src = msixRingFor(true, kMsixVecCe, 4);
  CHECK(src.intSetup == ((kMsixTmrOtherUs << kRingIntTmrShift) | (4u * kMsixBatchOtherEntries)));
  // The data path's receive ring: the rx user (200 us / 128 entries) on the chip's side.
  const MsixRingWords reo = msixRingFor(false, kMsixVecDp, 12);
  CHECK(reo.data == kMsixVecDp);
  CHECK(reo.intSetup == (((kMsixTmrRxUs / kRingDstTmrDiv) << kRingIntTmrShift) |
                         ((12u * kMsixBatchRxEntries) & kRingIntBatchMask)));
  // The data path's transmit ring: the tx user (1000 us / 256 entries) on the host's side.
  const MsixRingWords tcl = msixRingFor(true, kMsixVecDp, 8);
  CHECK(tcl.intSetup == ((kMsixTmrTxUs << kRingIntTmrShift) | ((8u * kMsixBatchTxEntries) & kRingIntBatchMask)));
}

// ---- the ring registers a program writes, with and without the wake ----
struct FakeChip {
  std::vector<std::pair<uint32_t, uint32_t>> writes;
  static uint32_t read(void *ctx, uint32_t) { (void)ctx; return 0; }
  static void write(void *ctx, uint32_t address, uint32_t value) { static_cast<FakeChip *>(ctx)->writes.push_back({address, value}); }
  uint32_t at(uint32_t address) const
  {
    for (const auto &w : writes) if (w.first == address) return w.second;
    return 0x5a5a5a5a;
  }
};

void ringProgram()
{
  pianowifi::Ce ce = {};
  pianowifi::CeRing ring = {};
  ring.entries = 16;
  ring.words = 4;
  ring.r0 = 0x1000;
  ring.theirs = nullptr;
  {
    // without the wake: no interrupt of any kind, exactly as before (piano-wifi-msix=0)
    FakeChip chip;
    pianowifi::ChipIo io = {&chip, FakeChip::read, FakeChip::write};
    pianowifi::cedetail::programRing(ce, io, ring, true);
    CHECK(chip.at(ring.r0 + pianowifi::kSrcRingConsumerInt0) == 0);
    CHECK(chip.at(ring.r0 + pianowifi::kRingMsiBaseLo) == 0x5a5a5a5a);   // never written
    CHECK(chip.at(ring.r0 + pianowifi::kRingMsiData) == 0x5a5a5a5a);
  }
  {
    FakeChip chip;
    pianowifi::ChipIo io = {&chip, FakeChip::read, FakeChip::write};
    const pianowifi::MsixRingWords w = pianowifi::msixRingFor(true, pianowifi::kMsixVecCe, ring.words);
    pianowifi::cedetail::programRing(ce, io, ring, true, &w);
    CHECK(chip.at(ring.r0 + pianowifi::kSrcRingConsumerInt0) == w.intSetup);
    CHECK(chip.at(ring.r0 + pianowifi::kSrcRingConsumerInt1) == 0);
    CHECK(chip.at(ring.r0 + pianowifi::kRingMsiBaseLo) == w.baseLo);
    CHECK(chip.at(ring.r0 + pianowifi::kRingMsiBaseHi) == w.baseHi);
    CHECK(chip.at(ring.r0 + pianowifi::kRingMsiData) == w.data);
  }
}

// ---- the ladder on a fake dispatch: completions replayed as interrupts, kicks from above, timeouts judged ----
struct LadderModel {
  pianowifi::Msix msix;
  uint32_t gen = 0;            // the wake word's generation
  uint64_t now = 0;            // ms
  uint64_t irqAt = ~0ull;      // when the chip's next completion becomes an interrupt
  uint32_t irqBits = 0;
  uint64_t kickAt = ~0ull;     // when a frame is queued from above
  uint64_t rxAt = ~0ull;       // when the rings move with no interrupt (a dead wake: the next poll finds the work)
  bool pending = false;        // the rings moved since the ladder last looked
  uint32_t turns = 0, sliceWakes = 0, kickWakes = 0, timeouts = 0;

  void deliver(uint32_t bits)
  {
    gen += 1;
    irqBits = bits;
    msix.delivered(bits);
  }
  // One turn + its sleep, in simulated time.
  void turn()
  {
    ++turns;
    if (msix.probingExpired(uint32_t(now))) msix.probeExpired();
    const bool work = pending;
    pending = false;
    if (irqAt <= now) {   // the chip's completion, delivered whatever the phase (the probe's interrupt among them)
      deliver(irqBits);
      irqAt = ~0ull;
      if (!msix.isLive()) return;
      ++sliceWakes;
      return;
    }
    if (!msix.isLive()) {
      now += 2;   // the polled interval (the fast rung; the back-off is poll_backoff_wifi_host's business)
      return;
    }
    if (kickAt <= now) {   // a queued frame: no sleep at all
      ++kickWakes;
      gen += 1;
      kickAt = ~0ull;
      return;
    }
    uint64_t wake = now + pianowifi::Msix::kMsixSliceMs;
    if (irqAt < wake) wake = irqAt;
    if (kickAt < wake) wake = kickAt;
    if (rxAt > now && rxAt <= wake) pending = true;   // the rings moved during the sleep, and no interrupt reported it
    now = wake;
    if (irqAt == now) {   // waking at the completion inside the slice: under a millisecond
      deliver(irqBits);
      ++sliceWakes;
      irqAt = ~0ull;
      return;
    }
    if (kickAt == now) {   // waking at the kick inside the slice
      ++kickWakes;
      gen += 1;
      kickAt = ~0ull;
      return;
    }
    ++timeouts;
    msix.sliceTimeout(work);
  }
  void run(uint64_t until)
  {
    while (now < until && msix.read() != pianowifi::Msix::fallback) turn();
  }
};

}  // namespace

int main()
{
  receiverFacts();
  ringWords();
  ringProgram();

  {
    // piano-wifi-msix=0: off, the polled path of before
    pianowifi::Msix m;
    m.begin(false, 100);
    CHECK(m.isPolled() && !m.isLive() && !m.isProbing());
    CHECK(m.sliceTimeout(true) == pianowifi::Msix::off);
    m.probeExpired();
    CHECK(m.read() == pianowifi::Msix::off);
  }
  {
    // the probe: one interrupt inside the window ends it live
    LadderModel l;
    l.msix.begin(true, 0);
    CHECK(l.msix.isProbing());
    l.irqAt = 700;
    l.run(1000);
    CHECK(l.msix.isLive());
    CHECK(l.msix.irqCount() == 1 && l.msix.lastBits == l.irqBits);
    CHECK(l.turns >= 100);   // the poll ran until the interrupt ended the probe
  }
  {
    // the probe's window ran out with nothing: fallback, and the poll interval is slept from here
    LadderModel l;
    l.msix.begin(true, 0);
    l.run(pianowifi::Msix::kMsixProbeWindowMs + 100);
    CHECK(l.msix.read() == pianowifi::Msix::fallback);
    CHECK(l.msix.why && l.msix.irqCount() == 0);
    const uint64_t at = l.now;
    l.run(at + 100);
    CHECK(l.turns >= 40);   // the 2 ms poll is back (the ladder turns again)
  }
  {
    // a completion inside a live slice: the ladder is woken by the interrupt, the poll interval is not slept
    LadderModel l;
    l.msix.begin(true, 0);
    l.now = 100;
    l.irqAt = 100;
    l.run(200);
    CHECK(l.msix.isLive());
    // steady state: a completion every 9 ms, slices of 50 ms: each completion wakes the ladder at once
    uint64_t until = l.now;
    for (unsigned i = 0; i < 10; ++i) {
      l.irqAt = until + 9;
      until += 50;
      l.run(until);
      CHECK(l.msix.isLive());
    }
    CHECK(l.sliceWakes >= 9 && l.timeouts <= 12);   // each window: one completion wake, one quiet timeout
    CHECK(l.turns <= 25);   // no 2 ms polling turns while live: one wake and one timeout per window
  }
  {
    // a frame queued from above ends the sleep at once (the pollKickTx path), even mid-slice
    LadderModel l;
    l.msix.begin(true, 0);
    l.now = 0;
    l.irqAt = 0;
    l.run(10);
    CHECK(l.msix.isLive());
    l.kickAt = 10;
    const uint64_t before = l.now;
    l.run(60);
    CHECK(l.kickWakes >= 1 && l.now <= before + pianowifi::Msix::kMsixSliceMs);
    CHECK(l.timeouts <= 2);   // at most the quiet slice before the kick and the one after it
  }
  {
    // a dead wake under load: timeouts whose rings moved are misses; eight in a row fall back
    LadderModel l;
    l.msix.begin(true, 0);
    l.now = 0;
    l.irqAt = 0;
    l.run(10);
    CHECK(l.msix.isLive());
    l.irqAt = ~0ull;   // the wake never fires again
    for (unsigned i = 0; i < 100 && l.msix.read() != pianowifi::Msix::fallback; ++i) {
      l.rxAt = l.now + 1;   // work each slice, delivered by no interrupt
      l.run(l.now + pianowifi::Msix::kMsixSliceMs + 1);
    }
    CHECK(l.msix.read() == pianowifi::Msix::fallback);
    CHECK(l.msix.misses >= pianowifi::Msix::kMsixMissLimit);
    CHECK(l.msix.why);
    const uint64_t at = l.now;
    l.run(at + 20);
    CHECK(l.turns >= 10);   // the polled ladder is back at once
  }
  {
    // an interrupt inside a miss run resets it; a quiet slice raises nothing
    pianowifi::Msix m;
    m.begin(true, 0);
    m.delivered(1u << pianowifi::kMsixVecMhiData);
    CHECK(m.isLive());
    for (unsigned i = 0; i < pianowifi::Msix::kMsixMissLimit - 1; ++i) CHECK(m.sliceTimeout(true) == pianowifi::Msix::live);
    CHECK(!m.delivered(1u << pianowifi::kMsixVecCe));   // delivered: the run starts over
    CHECK(m.isLive());
    for (unsigned i = 0; i < pianowifi::Msix::kMsixMissLimit - 1; ++i) CHECK(m.sliceTimeout(true) == pianowifi::Msix::live);
    for (unsigned i = 0; i < 100; ++i) CHECK(m.sliceTimeout(false) == pianowifi::Msix::live);   // quiet slices owe nothing
    CHECK(m.sliceTimeout(true) == pianowifi::Msix::fallback);
    CHECK(m.misses == 2 * (pianowifi::Msix::kMsixMissLimit - 1) + 1);
  }
  {
    // strays count; the fallback is never un-done, the probe expiry never lands on a live phase
    pianowifi::Msix m;
    m.begin(true, 0);
    for (unsigned i = 0; i < 5; ++i) m.stray();
    CHECK(m.isProbing() && m.strays == 5);
    m.delivered(1u << pianowifi::kMsixVecBhi);
    CHECK(m.isLive());
    m.probeExpired();
    CHECK(m.isLive());
    m.sliceTimeout(false);
    CHECK(m.isLive());
  }

  if (failures) {
    std::printf("msix_host: %u failure(s)\n", failures);
    return 1;
  }
  std::printf("msix_host: all checks passed\n");
  return 0;
}
