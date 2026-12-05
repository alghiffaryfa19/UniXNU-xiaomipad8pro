// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host test of the MSI wake (P0 K11 #3, WifiMsix.h + the ring words WifiCe.h/WifiDp.h program with): the receiver's
// register layout and the vector decode; the ring words' fields against ath12k's encodings; the probe that ends live or in
// the polled fallback; the ladder's slice model on a fake MSI-X dispatch (a completion replayed as an interrupt wakes the
// ladder inside its slice; the poll interval is not slept while live; a queued frame's kick wakes at once); the miss run
// that falls back and the interrupt that resets it; the strays; and the rings written without the wake keep their
// registers at zero (piano-wifi-msix=0 is the polled path of before).
//   The mission-mode MSI-X route (2026-12-02 REA): the endpoint capability walk (WifiBringup.h endpointCaps) finding the
// MSI (0x05) and MSI-X (0x11) capabilities in any order and stopping on a broken list; the capability decode and the
// table's BAR0 bounds (a wild table word never sends a write out of the mapped BAR; a table at or above the chip window's
// 0x80000 goes through the BAR accessors at its physical offsets — no window-register write, no remap, which is why the
// caller must hand the route bounded direct barRd/barWr and never the windowed chipRead/chipWrite); the entry words
// (address kConfig, data = the vector index, unmasked); the route program's order and its fail-safes (a firmware-preenabled
// MSI-X is function-masked and the mask's read back confirmed before the first table word and cleared only by the final
// enable after every entry verified; each entry's address low AND high, data and vector control read back; legacy MSI's
// enable off and confirmed before the MSI-X enable word — never both on); and the MSI capability re-armed after a clobber
// (the MSI-only endpoint). The rollback (msixRestoreRoute): MSI-X off and confirmed before the peer's re-arm step runs, a
// stuck enable aborts it — never both enables live.
//   c++ -std=c++20 -Wall -Wextra -Werror -I.. -I../../include msix_host.cpp
#include "WifiMsix.h"
#include "WifiBringup.h"
#include "WifiLink.h"
#include "WifiPbl.h"
#include <cstdio>
#include <utility>
#include <vector>

static unsigned checks, failures;
#define CHECK(c) do { ++checks; if (!(c)) { std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++failures; } } while (0)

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

struct FakeReceiver {
  pianowifi::Msix msix;
  pianoirq::StormGuard guard = pianoirq::stormGuard(100, 2000);
  uint32_t addrLo = 0, addrHi = ~0u, enabled = 0, masked = ~0u, status = ~0u, acked = 0;
  uint32_t attachCalls = 0, attachResult = 0, disableWrites = 0, wakes = 0;
  bool held = false, refuse = false;

  void write(uint32_t reg, uint32_t value)
  {
    using namespace pianowifi;
    switch (reg) {
      case kMsiRxAddrLo: addrLo = value; break;
      case kMsiRxAddrHi: addrHi = value; break;
      case kMsiRxIntrEnable(0):
        enabled = value;
        if (!value) ++disableWrites;
        break;
      case kMsiRxIntrMask(0): masked = value; break;
      case kMsiRxIntrStatus(0): acked = value; status &= ~value; break;
      default: CHECK(false); break;
    }
  }

  bool arm(uint32_t now)
  {
    return pianowifi::msixArmReceiver(msix, held, now, [&](uint32_t reg, uint32_t value) { write(reg, value); }, [&] {
      ++attachCalls;
      if (held || refuse) {
        attachResult = 0xe00002c5u;
        return false;
      }
      held = true;
      return true;
    });
  }

  void raise(unsigned vector)
  {
    const uint32_t bit = 1u << pianowifi::kMsixVecBit(vector);
    if (pianowifi::kMsixVecCtrl(vector) == 0) status |= bit & enabled & ~masked;
  }

  void dispatch()
  {
    using namespace pianowifi;
    msixDispatch(msix, status, [&](uint32_t bits) { write(kMsiRxIntrStatus(0), bits); },
                 [&] { guard.stray(1); }, [&] { ++wakes; });
  }
};

void receiverArmAndDispatch()
{
  using namespace pianowifi;
  FakeReceiver rx;
  CHECK(rx.arm(1));
  CHECK(rx.held && rx.attachCalls == 1 && rx.attachResult == 0 && rx.msix.isProbing());
  CHECK(rx.addrLo == uint32_t(kMsixTargetAddr) && rx.addrHi == 0);
  CHECK(kMsixMsiVectorCount == 32 && rx.enabled == 0xffffffffu && rx.masked == 0);
  CHECK(rx.acked == 0xffffffffu && rx.status == 0);

  const unsigned used[] = {kMsixVecBhi, kMsixVecMhiCtrl, kMsixVecMhiData, kMsixVecCe, kMsixVecDp};
  unsigned delivered = 0;
  for (unsigned vector : used) {
    const uint32_t bit = 1u << vector;
    rx.raise(vector);
    CHECK(rx.status == bit);
    rx.dispatch();
    ++delivered;
    CHECK(rx.status == 0 && rx.acked == bit && rx.msix.lastBits == bit);
    CHECK(rx.msix.isLive() && rx.msix.irqCount() == delivered && rx.wakes == delivered);
  }
  CHECK(rx.msix.strays == 0 && rx.guard.count == 0);

  // The next pass reprograms the receiver without any disable or second attach.
  rx.addrLo = 0;
  rx.masked = ~0u;
  rx.status = ~0u;
  CHECK(rx.arm(2));
  CHECK(rx.held && rx.attachCalls == 1 && rx.attachResult == 0 && rx.disableWrites == 0);
  CHECK(rx.addrLo == uint32_t(kMsixTargetAddr) && rx.enabled == 0xffffffffu && rx.masked == 0);
  CHECK(rx.status == 0 && rx.msix.isProbing() && rx.msix.lastBits == 0);
  const unsigned last = kMsixMsiVectorCount - 1;
  rx.raise(last);
  rx.dispatch();
  CHECK(rx.acked == 0x80000000u && rx.status == 0);
  CHECK(rx.msix.isProbing() && rx.msix.irqCount() == 0 && rx.wakes == delivered);
  CHECK(rx.msix.strays == 1 && rx.guard.count == 1);

  for (unsigned vector = 0; vector < kMsixMsiVectorCount; ++vector) rx.raise(vector);
  CHECK(rx.status == 0xffffffffu);
  rx.dispatch();
  CHECK(rx.acked == 0xffffffffu && rx.status == 0);
  CHECK(rx.msix.isLive() && rx.msix.lastBits == 0x1fu && rx.msix.irqCount() == 1 && rx.wakes == delivered + 1);
  CHECK(rx.msix.strays == 2 && rx.guard.count == 2);

  rx.dispatch();   // an empty entry takes the same guard path
  CHECK(rx.msix.strays == 3 && rx.guard.count == 3 && rx.wakes == delivered + 1);
  for (unsigned i = rx.guard.count; i < 2000; ++i) {
    rx.raise(last);
    rx.dispatch();
  }
  CHECK(!rx.guard.tripped && rx.guard.count == 2000);
  rx.raise(last);
  rx.dispatch();
  CHECK(rx.guard.tripped && rx.msix.strays == 2001 && rx.status == 0 && rx.wakes == delivered + 1);
  CHECK(rx.arm(3));   // the tripped distributor line still belongs to this driver
  CHECK(rx.guard.tripped && rx.attachCalls == 1 && rx.disableWrites == 0 && rx.enabled == 0xffffffffu);

  FakeReceiver refused;
  refused.refuse = true;
  CHECK(!refused.arm(1));
  CHECK(refused.attachCalls == 1 && refused.attachResult == 0xe00002c5u && !refused.held);
  CHECK(refused.enabled == 0 && refused.disableWrites == 1 && refused.msix.read() == Msix::off);
}

void receiverSplitDp()
{
  using namespace pianowifi;
  FakeReceiver rx;
  CHECK(rx.arm(1));
  rx.msix.setSplitDp(true);
  rx.raise(4);   // a residual message on the old shared DP vector
  rx.dispatch();
  CHECK(rx.acked == 0x10u && rx.status == 0 && rx.wakes == 0 && rx.msix.isProbing());
  CHECK(rx.msix.unassignedIrqs == 1 && rx.msix.unassignedBits == 0x10u);
  rx.dispatch();
  CHECK(rx.msix.unassignedIrqs == 1 && rx.msix.strays == 2);

  // Each latched bit is counted independently. A snapshot with two DP bits and CE still wakes once.
  rx.raise(5);
  rx.raise(9);
  rx.raise(3);
  rx.raise(31);
  rx.dispatch();
  CHECK(rx.acked == 0x80000228u && rx.status == 0 && rx.wakes == 1 && rx.msix.isLive());
  CHECK(rx.msix.dpIrqCount() == 1 && rx.msix.irqCount() == 1);
  CHECK(rx.msix.dpRingIrqCount(DpMsiRing::tcl) == 1 && rx.msix.dpRingIrqCount(DpMsiRing::rel3) == 1);
  CHECK(rx.msix.dpRingIrqCount(DpMsiRing::reo) == 0);
  CHECK(rx.msix.unassignedIrqs == 2 && rx.msix.unassignedBits == 0x80000010u && rx.guard.count == 3);
  for (unsigned vector = 5; vector <= 9; ++vector) {
    rx.raise(vector);
    rx.dispatch();
  }
  CHECK(rx.msix.dpIrqCount() == 6 && rx.wakes == 6);
  for (unsigned ring = 0; ring < kDpMsiRingCount; ++ring) {
    CHECK(rx.msix.dpRingIrqCount(DpMsiRing(ring)) == (ring == 0 || ring == 4 ? 2 : 1));
  }
  rx.msix.setSplitDp(false);
  rx.raise(9);
  rx.dispatch();
  CHECK(rx.msix.dpIrqCount() == 6 && rx.wakes == 6 && rx.msix.unassignedIrqs == 3);
  CHECK(rx.msix.unassignedBits == 0x80000210u);
}

// ---- the ring words: the fields ath12k programs, as this driver's users meet them ----
void ringWords()
{
  using namespace pianowifi;
  const MsixRingWords src = msixRingFor(MsixCeRing::src, kCeSrcDescWords, 16);
  CHECK(src.intSetup == 0x00000004u && src.intSetupLow == 0);   // batch 1, timer 0
  const MsixRingWords dst = msixRingFor(MsixCeRing::dst, kCeDstDescWords, 32);
  CHECK(dst.intSetup == 0x04000000u);                          // raw 1024 us in consumer IX0, batch 0
  CHECK(dst.intSetupLow == 58u);                               // (32 - 3) entries of two words each in IX1
  const MsixRingWords status = msixRingFor(MsixCeRing::status, kCeStatusDescWords, 32);
  CHECK(status.intSetup == 0x02000004u && status.intSetupLow == 0);   // 4096 us / 8, batch 1

  const MsixRingWords reo = msixRingWords(false, kMsixTargetAddr, kMsixVecDp, kMsixTmrRxUs, 12 * kMsixBatchRxEntries);
  CHECK(reo.data == kMsixVecDp);
  CHECK(reo.intSetup == 0x00190600u && reo.intSetupLow == 0);   // 200 us / 8, batch 128
  const MsixRingWords tcl = msixRingWords(true, kMsixTargetAddr, kMsixVecDp, kMsixTmrTxUs, 8 * kMsixBatchTxEntries);
  CHECK(tcl.intSetup == 0x03e80800u && tcl.intSetupLow == 0);   // raw 1000 us, batch 256
}

// ---- the ring registers a program writes, with and without the wake ----
struct FakeChip {
  static constexpr uint32_t unwritten = 0x5a5a5a5a;
  std::vector<std::pair<uint32_t, uint32_t>> writes;
  static uint32_t read(void *ctx, uint32_t) { (void)ctx; return 0; }
  static void write(void *ctx, uint32_t address, uint32_t value) { static_cast<FakeChip *>(ctx)->writes.push_back({address, value}); }
  uint32_t at(uint32_t address) const
  {
    for (auto w = writes.rbegin(); w != writes.rend(); ++w) if (w->first == address) return w->second;
    return unwritten;
  }
};

void ringProgram()
{
  using namespace pianowifi;
  std::vector<uint8_t> dma(256 * 1024);
  Arena arena;
  arenaInit(arena, dma.data(), 0x10000000, uint32_t(dma.size()));
  Ce ce;
  const bool planned = cePlan(ce, arena);
  CHECK(planned);
  if (!planned) return;
  const CeRing &src = ce.pipes[kCePipeCtrlOut].src;
  const CePipe &data = ce.pipes[kCePipeDataIn], &msg = ce.pipes[kCePipeMsgIn];
  for (bool msix : {false, true}) {
    FakeChip chip;
    ChipIo io = {&chip, FakeChip::read, FakeChip::write};
    ceProgram(ce, io, msix);
    CHECK(chip.at(src.r0 + kSrcRingConsumerInt0) == (msix ? 0x00000004u : 0));
    CHECK(chip.at(src.r0 + kSrcRingConsumerInt1) == 0);
    CHECK(chip.at(data.dst.r0 + kSrcRingConsumerInt0) == (msix ? 0x04000000u : 0));
    CHECK(chip.at(data.dst.r0 + kSrcRingConsumerInt1) == (msix ? 58u : 0));
    CHECK(chip.at(msg.dst.r0 + kSrcRingConsumerInt1) == (msix ? 122u : 0));
    CHECK(chip.at(data.status.r0 + kDstRingProducerInt) == (msix ? 0x02000004u : 0));
    for (const CeRing *ring : {&src, &data.dst, &data.status}) {
      CHECK(chip.at(ring->r0 + kRingMsiBaseLo) == (msix ? uint32_t(kMsixTargetAddr) : FakeChip::unwritten));
      CHECK(chip.at(ring->r0 + kRingMsiBaseHi) ==
            (msix ? (uint32_t(kMsixTargetAddr >> 32) | kRingMsiEnable) : FakeChip::unwritten));
      CHECK(chip.at(ring->r0 + kRingMsiData) == (msix ? kMsixVecCe : FakeChip::unwritten));
    }
  }
}

void lowThresholdWakeRefills()
{
  using namespace pianowifi;
  std::vector<uint8_t> dma(256 * 1024);
  Arena arena;
  arenaInit(arena, dma.data(), 0x10000000, uint32_t(dma.size()));
  Ce ce;
  const bool planned = cePlan(ce, arena, 1u << kCePipeMsgIn);
  CHECK(planned);
  if (!planned) return;
  FakeChip chip;
  const ChipIo io = {&chip, FakeChip::read, FakeChip::write};
  ceProgram(ce, io, true);
  CePipe &pipe = ce.pipes[kCePipeMsgIn];
  CHECK(cePostRx(ce, io, kCePipeMsgIn) == 62);

  // The chip consumes two buffers and updates both hardware pointers. Deliver only the CE DST low-threshold interrupt.
  const uint32_t low = chip.at(pipe.dst.r0 + kSrcRingConsumerInt1);
  const uint32_t filledWords = cedetail::pointerOf(pipe.dst, pipe.rxCount);
  CHECK(filledWords == 124 && filledWords > low);
  const uint32_t received = 2;
  for (uint32_t i = 0; i < received; ++i)
    cedetail::put32(pipe.status.va + i * pipe.status.words * sizeof(uint32_t), 1u << kCeStatusLenShift);
  *pipe.dst.theirs = cedetail::pointerOf(pipe.dst, received);
  *pipe.status.theirs = cedetail::pointerOf(pipe.status, received);

  FakeReceiver rx;
  CHECK(rx.arm(0));
  if (filledWords - *pipe.dst.theirs < low) rx.raise(chip.at(pipe.dst.r0 + kRingMsiData));
  rx.dispatch();
  CHECK(rx.wakes == 1 && rx.msix.isLive() && rx.msix.lastBits == 0x8);
  Link link;
  link.ce = &ce;
  link.io = io;
  link.step = kLinkHandOff;
  if (rx.wakes) linkRun(link, 1);
  CHECK(ce.received == received && ce.posted == pipe.rxCount + received);
  CHECK(pipe.dst.ours == 0 && chip.at(pipe.dst.r2) == 0);
  CHECK(chip.at(pipe.status.r2 + 4) == cedetail::pointerOf(pipe.status, received));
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

// ---- the endpoint's capability walk (WifiBringup.h endpointCaps) over fake config spaces ----
// 1 KiB of dwords; unwritten words read 0, whose next-pointer 0 ends every walk.
struct FakeCfg {
  uint32_t space[256] = {};
  void set(uint32_t off, uint32_t v) { space[off / 4] = v; }
  uint32_t operator()(uint32_t off) const { return space[off / 4]; }
};
constexpr uint32_t capWord(uint8_t next, uint8_t id, uint16_t ctrl) { return uint32_t(next) << 8 | id | uint32_t(ctrl) << 16; }

void walkCaps()
{
  using pianowifi::endpointCaps;
  {   // MSI only (the pre-2026-12-02 walk's finding)
    FakeCfg c;
    c.set(0x34, 0x50);
    c.set(0x50, capWord(0, 0x05, 0x0081));   // enabled, 64-bit, one vector
    pianowifi::LinkState l;
    endpointCaps(l, c);
    CHECK(l.endpointMsiCap == 0x50 && l.endpointCap == 0);
    CHECK(l.endpointMsixCap == 0 && l.endpointMsixCtrl == 0 && l.endpointMsixTable == 0 && l.endpointMsixPba == 0);
  }
  {   // MSI-X only: the three words recorded
    FakeCfg c;
    c.set(0x34, 0x60);
    c.set(0x60, capWord(0, 0x11, 0x8007));   // enabled, function mask clear, 8 entries
    c.set(0x64, 0x00002000u);                // table in BAR0 at 0x2000
    c.set(0x68, 0x00003000u);                // PBA in BAR0 at 0x3000
    pianowifi::LinkState l;
    endpointCaps(l, c);
    CHECK(l.endpointMsiCap == 0 && l.endpointCap == 0);
    CHECK(l.endpointMsixCap == 0x60 && l.endpointMsixCtrl == 0x8007);
    CHECK(l.endpointMsixTable == 0x2000 && l.endpointMsixPba == 0x3000);
  }
  {   // both, plus the PCIe capability first: the list's order is the walk's order, every id recorded
    FakeCfg c;
    c.set(0x34, 0x40);
    c.set(0x40, capWord(0x50, 0x10, 0));     // PCI Express
    c.set(0x50, capWord(0x60, 0x05, 0x0000));   // MSI, not enabled
    c.set(0x60, capWord(0, 0x11, 0x0010));   // MSI-X, not enabled, 17 entries
    c.set(0x64, 0x00000041u);                // table bir 1 at 0x40
    c.set(0x68, 0x00000081u);                // PBA bir 1 at 0x80
    pianowifi::LinkState l;
    endpointCaps(l, c);
    CHECK(l.endpointCap == 0x40 && l.endpointMsiCap == 0x50 && l.endpointMsixCap == 0x60);
    CHECK(l.endpointMsixCtrl == 0x0010 && l.endpointMsixTable == 0x41 && l.endpointMsixPba == 0x81);
  }
  {   // a list that loops must end on the guard, and a next pointer out of [0x40, 0x100) stops the walk
    FakeCfg c;
    c.set(0x34, 0x50);
    c.set(0x50, capWord(0x50, 0x05, 0));   // next: itself
    pianowifi::LinkState l;
    endpointCaps(l, c);                    // returns: 16 hops at most
    CHECK(l.endpointMsiCap == 0x50);
    c.set(0x50, capWord(0xfe, 0x05, 0));   // next 0xfc: the last legal hop, whose word is unwritten (0)
    endpointCaps(l, c);
    CHECK(l.endpointMsiCap == 0x50);
    c.set(0x50, capWord(0x12, 0x05, 0));   // next 0x10: below the capability area
    endpointCaps(l, c);
    CHECK(l.endpointMsiCap == 0x50);
  }
}

// ---- the MSI-X capability decode and the table's bounds ----
void msixCapDecodeAndBounds()
{
  using namespace pianowifi;
  const MsixCapInfo on = msixCapInfo(0x8007, 0x00002000u, 0x00003001u);
  CHECK(on.present && on.enabled && !on.funcMask && on.tableSize == 8);
  CHECK(on.tableBir == 0 && on.tableOffset == 0x2000 && on.pbaBir == 1 && on.pbaOffset == 0x3000);
  const MsixCapInfo masked = msixCapInfo(0xc7ff, 0x00000007u, 0);
  CHECK(masked.enabled && masked.funcMask && masked.tableSize == 2048);   // the full 10:0 field
  const MsixCapInfo off = msixCapInfo(0x0014, 0x41, 0);
  CHECK(!off.enabled && !off.funcMask && off.tableSize == 21 && off.tableBir == 1 && off.tableOffset == 0x40);
  CHECK(!MsixCapInfo{}.present);

  const uint64_t bar0 = 0x200000;   // the WCN7850's 2 MiB BAR0 (WifiHw.h kBar0BytesExpected)
  CHECK(msixTableInBar0(on, msixProgramCount(on.tableSize), bar0));
  CHECK(msixTableInBar0(on, 5, bar0));
  CHECK(msixTableInBar0(on, 1, bar0));
  {   // the last byte of the BAR: offset 0x1fff00 + 16 entries * 16 bytes == bar0 exactly
    MsixCapInfo edge = on;
    edge.tableOffset = uint32_t(bar0) - kMsixTableMaxEntries * kMsixEntryBytes;
    CHECK(msixTableInBar0(edge, kMsixTableMaxEntries, bar0));
    edge.tableOffset += kMsixEntryBytes;   // one entry past the end
    CHECK(!msixTableInBar0(edge, kMsixTableMaxEntries, bar0));
  }
  {   // rejections: another BAR, no entries, nothing found, a wild offset, a misaligned table
    MsixCapInfo bad = on;
    bad.tableBir = 1;
    CHECK(!msixTableInBar0(bad, 8, bar0));
    bad = on;
    CHECK(!msixTableInBar0(bad, 0, bar0));
    CHECK(!msixTableInBar0(MsixCapInfo{}, 4, bar0));
    bad = on;
    bad.tableOffset = 0xffffff00u;   // beyond the BAR without overflowing the sum
    CHECK(!msixTableInBar0(bad, 16, bar0));
    bad = on;
    bad.tableOffset = 0x2003u;       // not 8-byte aligned
    CHECK(!msixTableInBar0(bad, 8, bar0));
  }
  CHECK(msixProgramCount(1) == 1 && msixProgramCount(5) == 5 && msixProgramCount(16) == 16);
  CHECK(msixProgramCount(17) == 16 && msixProgramCount(2048) == 16);
}

// ---- the entry words: the receiver's address, data = the entry's index, unmasked ----
void entryWords()
{
  using namespace pianowifi;
  for (uint32_t vec = 0; vec < 16; ++vec) {
    const MsixEntryWords w = msixEntryWords(kMsixTargetAddr, vec);
    CHECK(w.addrLo == uint32_t(kMsixTargetAddr) && w.addrLo == 0x40100000u);
    CHECK(w.addrHi == uint32_t(kMsixTargetAddr >> 32) && w.addrHi == 0);
    CHECK(w.data == vec && w.ctrl == 0);
  }
}

// ---- the route program (WifiMsix.h msixProgramRoute) over a fake BAR0 and config space ----
// Every write is journalled in order (BAR or config, offset, value); reads come from the memories, so a readback is what a
// write left — except where a test breaks the device on purpose (a word that does not stick).
struct FakeBus {
  static constexpr uint32_t kBarBytes = 0x200000;
  std::vector<uint32_t> bar = std::vector<uint32_t>(kBarBytes / 4, 0);
  FakeCfg cfg;
  struct Write { bool cfgSpace; uint32_t off, value; };
  std::vector<Write> journal;
  bool stickCfg = true;        // config-space writes take
  uint32_t barRd(uint32_t off) const { return bar[off / 4]; }
  void barWr(uint32_t off, uint32_t v)
  {
    CHECK(off < kBarBytes && (off & 3) == 0);   // the owner bounds-checks; the fake must never see an out-of-BAR offset
    bar[off / 4] = v;
    journal.push_back({false, off, v});
  }
  uint32_t cfgRd(uint32_t off) const { return cfg(off); }
  void cfgWr(uint32_t off, uint32_t v)
  {
    journal.push_back({true, off, v});
    if (stickCfg) cfg.set(off, v);
  }
  // The endpoint after the walk: an MSI capability (0x50) enabled for one vector at a clobbered address, an MSI-X capability
  // (0x60) not enabled, its table in BAR0 at 0x2000, 8 entries.
  void endpoint()
  {
    cfg.set(0x04, 0x0007);                 // command: memory, master, no INTx disable yet
    cfg.set(0x50, capWord(0, 0x05, 0x0081));   // MSI enabled, 64-bit, one vector
    cfg.set(0x54, 0xdeadbeef);             // the address as the firmware's PCIe init clobbered it
    cfg.set(0x58, 0);
    cfg.set(0x5c, 0x1234);                 // its data
    cfg.set(0x60, capWord(0, 0x11, 0x0007));   // MSI-X off, no function mask, 8 entries
    cfg.set(0x64, 0x00002000u);
    cfg.set(0x68, 0x00003000u);
  }
  pianowifi::MsixCapInfo mx() const
  {
    return pianowifi::msixCapInfo(uint16_t(cfg(0x60) >> 16), cfg(0x64), cfg(0x68));
  }
  unsigned cfgWrites() const
  {
    unsigned n = 0;
    for (const Write &w : journal) n += w.cfgSpace;
    return n;
  }
};

void routeProgram()
{
  using namespace pianowifi;
  {
    // The boot's route: 8 entries programmed and read back, legacy MSI off, MSI-X on, in that order.
    FakeBus bus;
    bus.endpoint();
    const MsixCapInfo mx = bus.mx();
    const char *why = msixProgramRoute(0x50, 0x60, uint16_t(bus.cfgRd(0x60) >> 16), mx, kMsixTargetAddr, FakeBus::kBarBytes,
                                       [&](uint32_t off) { return bus.cfgRd(off); },
                                       [&](uint32_t off, uint32_t v) { bus.cfgWr(off, v); },
                                       [&](uint32_t off) { return bus.barRd(off); },
                                       [&](uint32_t off, uint32_t v) { bus.barWr(off, v); });
    CHECK(!why);
    CHECK(bus.cfg(0x64) == 0x00002000u);   // the walk's words unchanged
    // The first 8 * 4 journal writes are the table, in offset order, then the two control words.
    CHECK(bus.journal.size() == 8 * 4 + 2);
    for (uint32_t i = 0; i < 8; ++i) {
      const uint32_t at = 0x2000 + i * kMsixEntryBytes;
      const MsixEntryWords w = msixEntryWords(kMsixTargetAddr, i);
      CHECK(bus.journal[i * 4 + 0].off == at + 0 && bus.journal[i * 4 + 0].value == w.addrLo);
      CHECK(bus.journal[i * 4 + 1].off == at + 4 && bus.journal[i * 4 + 1].value == w.addrHi);
      CHECK(bus.journal[i * 4 + 2].off == at + 8 && bus.journal[i * 4 + 2].value == w.data);
      CHECK(bus.journal[i * 4 + 3].off == at + 12 && bus.journal[i * 4 + 3].value == w.ctrl);
      CHECK(bus.barRd(at + 0) == w.addrLo && bus.barRd(at + 8) == w.data && bus.barRd(at + 12) == w.ctrl);
    }
    CHECK(bus.journal[32].cfgSpace && bus.journal[32].off == 0x50);   // legacy MSI first
    CHECK(bus.journal[33].cfgSpace && bus.journal[33].off == 0x60);   // then MSI-X
    CHECK((bus.journal[32].value >> 16 & kMsiCtlEnable) == 0);        // the MSI-off word itself carries enable 0
    CHECK((bus.cfgRd(0x50) >> 16 & kMsiCtlEnable) == 0);              // the MSI enable cleared
    CHECK((bus.cfgRd(0x50) & 0xffffu) == 0x0005u);                    // id and next untouched
    const uint32_t mxCtl = bus.cfgRd(0x60) >> 16;
    CHECK((mxCtl & kMsixCtlEnable) && !(mxCtl & kMsixCtlFuncMask));   // on, nothing masked
    CHECK(bus.cfgRd(0x60) == (0x00000011u | (0x8007u << 16)));
  }
  {
    // An entry whose data does not stick: no control word written, both enables as they were.
    FakeBus bus;
    bus.endpoint();
    auto brokenRd = [&](uint32_t off) { return (off & 0xf) == 8 ? 0xbaad5a5au : bus.barRd(off); };
    const MsixCapInfo mx = bus.mx();
    const char *why = msixProgramRoute(0x50, 0x60, uint16_t(bus.cfgRd(0x60) >> 16), mx, kMsixTargetAddr, FakeBus::kBarBytes,
                                       [&](uint32_t off) { return bus.cfgRd(off); },
                                       [&](uint32_t off, uint32_t v) { bus.cfgWr(off, v); },
                                       [&](uint32_t off) { return brokenRd(off); },
                                       [&](uint32_t off, uint32_t v) { bus.barWr(off, v); });
    CHECK(why);
    CHECK(bus.cfgWrites() == 0);                                      // neither enable touched
    CHECK((bus.cfgRd(0x50) >> 16 & kMsiCtlEnable) != 0);              // MSI as it was
    CHECK(!(bus.cfgRd(0x60) >> 16 & kMsixCtlEnable));                 // MSI-X still off
  }
  {
    // The MSI-X control does not read back (the device ignores control-word writes, its id stays): the fail-safe why, after
    // the entries and the MSI word.
    FakeBus bus;
    bus.endpoint();
    auto blindWr = [&](uint32_t off, uint32_t v) {
      bus.cfgWr(off, off == 0x60 ? (v & 0xffffu) | (bus.cfg(0x60) & 0xffff0000u) : v);   // the control half never takes
    };
    const uint32_t mxSave = bus.cfg(0x60);
    const MsixCapInfo mx = pianowifi::msixCapInfo(uint16_t(mxSave >> 16), bus.cfgRd(0x64), bus.cfgRd(0x68));
    const char *why = msixProgramRoute(0x50, 0x60, uint16_t(mxSave >> 16), mx, kMsixTargetAddr, FakeBus::kBarBytes,
                                       [&](uint32_t off) { return bus.cfgRd(off); },
                                       [&](uint32_t off, uint32_t v) { blindWr(off, v); },
                                       [&](uint32_t off) { return bus.barRd(off); },
                                       [&](uint32_t off, uint32_t v) { bus.barWr(off, v); });
    CHECK(why);
    CHECK((bus.cfgRd(0x50) >> 16 & kMsiCtlEnable) == 0);              // the MSI word went out first and took
    CHECK(bus.cfgWrites() == 2 && bus.journal[32].off == 0x50);       // then the MSI-X word, whose control never took
  }
  {
    // The capabilities gone under the route: the why comes before any BAR write.
    FakeBus bus;
    bus.endpoint();
    bus.cfg.set(0x50, capWord(0, 0x0a, 0));   // the MSI capability became something else
    const MsixCapInfo mx = bus.mx();
    const char *why = msixProgramRoute(0x50, 0x60, uint16_t(bus.cfgRd(0x60) >> 16), mx, kMsixTargetAddr, FakeBus::kBarBytes,
                                       [&](uint32_t off) { return bus.cfgRd(off); },
                                       [&](uint32_t off, uint32_t v) { bus.cfgWr(off, v); },
                                       [&](uint32_t off) { return bus.barRd(off); },
                                       [&](uint32_t off, uint32_t v) { bus.barWr(off, v); });
    CHECK(why);
    CHECK(bus.journal.empty());
    bus = FakeBus();
    bus.endpoint();
    bus.cfg.set(0x60, capWord(0, 0x12, 0x0014));   // the MSI-X capability became something else
    const MsixCapInfo mx2 = pianowifi::msixCapInfo(0x0014, bus.cfgRd(0x64), bus.cfgRd(0x68));
    const char *why2 = msixProgramRoute(0x50, 0x60, 0x0014, mx2, kMsixTargetAddr, FakeBus::kBarBytes,
                                        [&](uint32_t off) { return bus.cfgRd(off); },
                                        [&](uint32_t off, uint32_t v) { bus.cfgWr(off, v); },
                                        [&](uint32_t off) { return bus.barRd(off); },
                                        [&](uint32_t off, uint32_t v) { bus.barWr(off, v); });
    CHECK(why2);
    CHECK(bus.journal.empty());
  }
  {
    // A table outside the mapped BAR0: refused before any write (the fail-safe bounds of msixTableInBar0).
    FakeBus bus;
    bus.endpoint();
    bus.cfg.set(0x64, 0x00000041u);   // bir 1
    const MsixCapInfo mx = pianowifi::msixCapInfo(uint16_t(bus.cfgRd(0x60) >> 16), 0x41, bus.cfgRd(0x68));
    const char *why = msixProgramRoute(0x50, 0x60, uint16_t(bus.cfgRd(0x60) >> 16), mx, kMsixTargetAddr, FakeBus::kBarBytes,
                                       [&](uint32_t off) { return bus.cfgRd(off); },
                                       [&](uint32_t off, uint32_t v) { bus.cfgWr(off, v); },
                                       [&](uint32_t off) { return bus.barRd(off); },
                                       [&](uint32_t off, uint32_t v) { bus.barWr(off, v); });
    CHECK(why);
    CHECK(bus.journal.empty());
  }
  {
    // No MSI capability beside the MSI-X one: the entries and the MSI-X word only.
    FakeBus bus;
    bus.endpoint();
    const MsixCapInfo mx = bus.mx();
    const char *why = msixProgramRoute(0, 0x60, uint16_t(bus.cfgRd(0x60) >> 16), mx, kMsixTargetAddr, FakeBus::kBarBytes,
                                       [&](uint32_t off) { return bus.cfgRd(off); },
                                       [&](uint32_t off, uint32_t v) { bus.cfgWr(off, v); },
                                       [&](uint32_t off) { return bus.barRd(off); },
                                       [&](uint32_t off, uint32_t v) { bus.barWr(off, v); });
    CHECK(!why);
    CHECK(bus.journal.size() == 8 * 4 + 1);
    CHECK((bus.cfgRd(0x60) >> 16 & kMsixCtlEnable) != 0);
  }
  {   // P1 regression: a table at or above the chip window's 0x80000 goes through the BAR accessors at its physical
      // offsets — no window-register write and no remapped alias, which is why the caller hands the route bounded
      // direct barRd/barWr and never the windowed chipRead/chipWrite.
    FakeBus bus;
    bus.endpoint();
    bus.cfg.set(0x64, 0x00180000u);   // table bir 0 at 0x180000 (>= 0x80000), 8-byte aligned, 8 entries * 16 B inside
    const MsixCapInfo mx = pianowifi::msixCapInfo(uint16_t(bus.cfgRd(0x60) >> 16), bus.cfgRd(0x64), bus.cfgRd(0x68));
    CHECK(msixTableInBar0(mx, msixProgramCount(mx.tableSize), FakeBus::kBarBytes));
    const char *why = msixProgramRoute(0x50, 0x60, uint16_t(bus.cfgRd(0x60) >> 16), mx, kMsixTargetAddr, FakeBus::kBarBytes,
                                       [&](uint32_t off) { return bus.cfgRd(off); },
                                       [&](uint32_t off, uint32_t v) { bus.cfgWr(off, v); },
                                       [&](uint32_t off) { return bus.barRd(off); },
                                       [&](uint32_t off, uint32_t v) { bus.barWr(off, v); });
    CHECK(!why);
    unsigned barWrites = 0;
    for (const auto &w : bus.journal) {
      if (w.cfgSpace) continue;
      ++barWrites;
      CHECK(w.off >= 0x180000 && w.off < 0x180000 + 8 * kMsixEntryBytes);   // the physical offsets, un-remapped
      CHECK(w.off != pianowifi::kChipWindowReg);                            // no window-register write
    }
    CHECK(barWrites == 8 * 4);                                              // nothing landed on a windowed alias either
    CHECK(bus.barRd(0x180000) == uint32_t(kMsixTargetAddr) && bus.barRd(0x180008) == 0 &&
          bus.barRd(0x18000c) == 0 && bus.barRd(0x180018) == 1);            // entry 0's words and entry 1's data, in the BAR
  }
  {   // P1 regression: the firmware left MSI-X enabled — the function mask goes out first and is confirmed before the
      // first table word, and the only word that clears it is the final enable after every entry verified.
    FakeBus bus;
    bus.endpoint();
    bus.cfg.set(0x60, capWord(0, 0x11, 0x8007));   // MSI-X enabled, function mask clear, as the firmware left it
    const MsixCapInfo mx = bus.mx();
    const char *why = msixProgramRoute(0x50, 0x60, uint16_t(bus.cfgRd(0x60) >> 16), mx, kMsixTargetAddr, FakeBus::kBarBytes,
                                       [&](uint32_t off) { return bus.cfgRd(off); },
                                       [&](uint32_t off, uint32_t v) { bus.cfgWr(off, v); },
                                       [&](uint32_t off) { return bus.barRd(off); },
                                       [&](uint32_t off, uint32_t v) { bus.barWr(off, v); });
    CHECK(!why);
    CHECK(bus.journal.size() == 8 * 4 + 3);                           // the quiesce word joins the table and the two enables
    CHECK(bus.journal[0].cfgSpace && bus.journal[0].off == 0x60);     // the mask first
    CHECK(bus.journal[0].value >> 16 & kMsixCtlFuncMask);
    CHECK(!bus.journal[1].cfgSpace);                                  // then the table words
    CHECK(bus.journal[33].cfgSpace && bus.journal[33].off == 0x50);   // MSI off
    CHECK(bus.journal[34].cfgSpace && bus.journal[34].off == 0x60);   // the final enable, mask clear
    CHECK(!(bus.journal[34].value >> 16 & kMsixCtlFuncMask) && (bus.journal[34].value >> 16 & kMsixCtlEnable));
  }
  {   // P1 regression: a firmware that ignores control writes while enabled — the mask cannot be confirmed, the route
      // refuses before any table word, and both enables are exactly as the firmware left them.
    FakeBus bus;
    bus.endpoint();
    bus.cfg.set(0x60, capWord(0, 0x11, 0x8007));
    auto blindWr = [&](uint32_t off, uint32_t v) {
      bus.cfgWr(off, off == 0x60 ? (v & 0xffffu) | (bus.cfg(0x60) & 0xffff0000u) : v);   // the control half never takes
    };
    const MsixCapInfo mx = bus.mx();
    const char *why = msixProgramRoute(0x50, 0x60, uint16_t(bus.cfgRd(0x60) >> 16), mx, kMsixTargetAddr, FakeBus::kBarBytes,
                                       [&](uint32_t off) { return bus.cfgRd(off); },
                                       [&](uint32_t off, uint32_t v) { blindWr(off, v); },
                                       [&](uint32_t off) { return bus.barRd(off); },
                                       [&](uint32_t off, uint32_t v) { bus.barWr(off, v); });
    CHECK(why);
    CHECK(bus.cfgWrites() == 1 && bus.journal[0].cfgSpace && bus.journal[0].off == 0x60);   // the mask attempt alone
    CHECK((bus.cfgRd(0x50) >> 16 & kMsiCtlEnable) != 0);             // MSI as the firmware left it
    CHECK(bus.cfgRd(0x60) >> 16 & kMsixCtlEnable);                   // MSI-X still the firmware's, its mask never confirmed
  }
  {   // P1 regression: the entry's upper address word does not stick (a failed zero write leaves non-zero upper bits) —
      // the entry is rejected and no enable moves, so no message can be routed to a wrong 64-bit address.
    FakeBus bus;
    bus.endpoint();
    auto stuckHi = [&](uint32_t off) { return (off & 0xf) == 4 ? 0x00010000u : bus.barRd(off); };
    const MsixCapInfo mx = bus.mx();
    const char *why = msixProgramRoute(0x50, 0x60, uint16_t(bus.cfgRd(0x60) >> 16), mx, kMsixTargetAddr, FakeBus::kBarBytes,
                                       [&](uint32_t off) { return bus.cfgRd(off); },
                                       [&](uint32_t off, uint32_t v) { bus.cfgWr(off, v); },
                                       [&](uint32_t off) { return stuckHi(off); },
                                       [&](uint32_t off, uint32_t v) { bus.barWr(off, v); });
    CHECK(why);
    CHECK(bus.cfgWrites() == 0);                                     // neither enable touched
    CHECK((bus.cfgRd(0x50) >> 16 & kMsiCtlEnable) != 0);             // MSI as it was
    CHECK(!(bus.cfgRd(0x60) >> 16 & kMsixCtlEnable));                // MSI-X still off
  }
  {   // P1 regression (the forward transition): the legacy MSI enable will not clear — the route aborts before the
      // MSI-X enable word goes out, so the two are never both on.
    FakeBus bus;
    bus.endpoint();
    auto stickyMsi = [&](uint32_t off, uint32_t v) {
      bus.cfgWr(off, off == 0x50 ? (v & 0xffffu) | (bus.cfg(0x50) & 0xffff0000u) : v);   // 0x50's control half never takes
    };
    const MsixCapInfo mx = bus.mx();
    const char *why = msixProgramRoute(0x50, 0x60, uint16_t(bus.cfgRd(0x60) >> 16), mx, kMsixTargetAddr, FakeBus::kBarBytes,
                                       [&](uint32_t off) { return bus.cfgRd(off); },
                                       [&](uint32_t off, uint32_t v) { stickyMsi(off, v); },
                                       [&](uint32_t off) { return bus.barRd(off); },
                                       [&](uint32_t off, uint32_t v) { bus.barWr(off, v); });
    CHECK(why);
    CHECK(bus.cfgWrites() == 1 && bus.journal[32].cfgSpace && bus.journal[32].off == 0x50);   // the MSI-off write only
    CHECK((bus.cfgRd(0x50) >> 16 & kMsiCtlEnable) != 0);             // stuck as it was
    CHECK(!(bus.cfgRd(0x60) >> 16 & kMsixCtlEnable));                // and MSI-X was never enabled
  }
}

void routeSplitDp()
{
  using namespace pianowifi;
  auto program = [](FakeBus &bus, bool splitDp) {
    return msixProgramRoute(0x50, 0x60, uint16_t(bus.cfgRd(0x60) >> 16), bus.mx(), kMsixTargetAddr, FakeBus::kBarBytes,
                            [&](uint32_t off) { return bus.cfgRd(off); },
                            [&](uint32_t off, uint32_t v) { bus.cfgWr(off, v); },
                            [&](uint32_t off) { return bus.barRd(off); },
                            [&](uint32_t off, uint32_t v) { bus.barWr(off, v); }, splitDp);
  };
  FakeBus small;
  small.endpoint();
  small.cfg.set(0x60, capWord(0, 0x11, 0x0008));   // nine entries leave out vector 9
  CHECK(program(small, true) && small.journal.empty());
  CHECK(!program(small, false));

  FakeBus shared, split;
  for (FakeBus *bus : {&shared, &split}) {
    bus->endpoint();
    bus->cfg.set(0x60, capWord(0, 0x11, 0x001f));   // 32 advertised, writes bounded at 16
    CHECK(!program(*bus, bus == &split));
  }
  CHECK(shared.bar == split.bar && shared.journal.size() == 16 * 4 + 2 && split.journal.size() == shared.journal.size());
  for (unsigned i = 0; i < shared.journal.size() && i < split.journal.size(); ++i) {
    const auto &a = shared.journal[i], &b = split.journal[i];
    CHECK(a.cfgSpace == b.cfgSpace && a.off == b.off && a.value == b.value);
  }
  for (unsigned vector = 5; vector <= 9; ++vector) {
    const uint32_t at = 0x2000 + vector * kMsixEntryBytes;
    CHECK(split.barRd(at) == 0x40100000u && split.barRd(at + 4) == 0);
    CHECK(split.barRd(at + 8) == vector && split.barRd(at + 12) == 0);
  }
}

// ---- the rollback (WifiMsix.h msixRestoreRoute): MSI-X off and CONFIRMED before the peer's re-arm step ----
void routeRollback()
{
  using namespace pianowifi;
  {   // the order: the MSI-X enable word first, its read back confirmed, and only then the re-arm step runs
    FakeBus bus;
    bus.endpoint();
    bus.cfg.set(0x60, capWord(0, 0x11, 0x8007));   // MSI-X enabled (the failure came after the route's enable)
    unsigned msiCalls = 0;
    const bool on = msixRestoreRoute(0x60,
                                     [&](uint32_t off) { return bus.cfgRd(off); },
                                     [&](uint32_t off, uint32_t v) { bus.cfgWr(off, v); },
                                     [&] { ++msiCalls; return true; });
    CHECK(on && msiCalls == 1);
    CHECK(bus.cfgWrites() == 1);
    CHECK(bus.journal[0].cfgSpace && bus.journal[0].off == 0x60);
    CHECK((bus.journal[0].value >> 16 & kMsixCtlEnable) == 0);       // the disable went out first
    CHECK(!(bus.cfgRd(0x60) >> 16 & kMsixCtlEnable));                // and it took
  }
  {   // the stuck enable: the peer's re-arm step is never called — never both enables live at once
    FakeBus bus;
    bus.endpoint();
    bus.cfg.set(0x60, capWord(0, 0x11, 0x8007));
    auto blindWr = [&](uint32_t off, uint32_t v) {
      bus.cfgWr(off, off == 0x60 ? (v & 0xffffu) | (bus.cfg(0x60) & 0xffff0000u) : v);   // the control half never takes
    };
    unsigned msiCalls = 0;
    const bool on = msixRestoreRoute(0x60,
                                     [&](uint32_t off) { return bus.cfgRd(off); },
                                     [&](uint32_t off, uint32_t v) { blindWr(off, v); },
                                     [&] { ++msiCalls; return true; });
    CHECK(!on && msiCalls == 0);
    CHECK(bus.cfgRd(0x60) >> 16 & kMsixCtlEnable);                   // MSI-X stuck as it was
    CHECK((bus.cfgRd(0x50) >> 16 & kMsiCtlEnable) != 0);             // and the peer untouched: no dual enable
  }
  {   // no MSI capability beside the MSI-X one: the disable still runs, the re-arm step's refusal comes back as false
    FakeBus bus;
    bus.endpoint();
    unsigned msiCalls = 0;
    const bool on = msixRestoreRoute(0x60,
                                     [&](uint32_t off) { return bus.cfgRd(off); },
                                     [&](uint32_t off, uint32_t v) { bus.cfgWr(off, v); },
                                     [&] { ++msiCalls; return false; });
    CHECK(!on && msiCalls == 1);
    CHECK(!(bus.cfgRd(0x60) >> 16 & kMsixCtlEnable));                // MSI-X off regardless
  }
}

// ---- the MSI-only endpoint: the capability re-armed after the EE switch clobbered it (WifiPbl.h msiEnable) ----
void msiReArm()
{
  using namespace pianowifi;
  {   // 64-bit capability, as the walk's word says
    FakeCfg c;
    c.set(0x04, 0x0007);
    c.set(0x50, capWord(0, 0x05, 0x0081));   // enabled, 64-bit, one vector
    c.set(0x54, 0xdeadbeef);                 // the address the firmware left
    c.set(0x58, 0);
    c.set(0x5c, 0x1234);                     // its data
    MsiSetup m;
    const bool on = msiEnable(m, [&](uint32_t off) { return c(off); }, [&](uint32_t off, uint32_t v) { c.set(off, v); }, 0x50, kMsixTargetAddr, 0, 32);
    CHECK(on);
    CHECK(m.enabled && m.is64);
    CHECK(c(0x54) == uint32_t(kMsixTargetAddr) && c(0x58) == 0);   // the receiver's address back
    CHECK((c(0x5c) & 0xffffu) == 0);                               // data base 0
    CHECK((c(0x50) >> 16 & kMsiCtlEnable) != 0 && (c(0x50) >> 16 & kMsiCtlMmeMask) == 5u << 4);   // 32 vectors on
    CHECK(c(0x04) & kCommandIntxDisable);                          // INTx off with it
    CHECK((c(0x04) & 0x3u) == 0x3u);                               // memory and master kept
  }
  {   // a 32-bit capability takes the receiver's address too; one too wide for it, or no capability, fails with a why
    FakeCfg c;
    c.set(0x50, capWord(0, 0x05, 0x0001));   // 32-bit, off
    MsiSetup m;
    CHECK(msiEnable(m, [&](uint32_t off) { return c(off); }, [&](uint32_t off, uint32_t v) { c.set(off, v); }, 0x50, kMsixTargetAddr, 0, 32));
    CHECK(m.enabled && !m.is64 && c(0x54) == uint32_t(kMsixTargetAddr));
    MsiSetup bad;
    CHECK(!msiEnable(bad, [&](uint32_t off) { return c(off); }, [&](uint32_t off, uint32_t v) { c.set(off, v); }, 0x50, 0x140000000ull, 0, 32));
    CHECK(bad.why && !bad.enabled);
    MsiSetup none;
    CHECK(!msiEnable(none, [&](uint32_t off) { return c(off); }, [&](uint32_t off, uint32_t v) { c.set(off, v); }, 0, kMsixTargetAddr, 0, 32));
    CHECK(none.why && !none.enabled);
  }
}

}  // namespace

int main()
{
  receiverFacts();
  receiverArmAndDispatch();
  receiverSplitDp();
  ringWords();
  ringProgram();
  lowThresholdWakeRefills();
  walkCaps();
  msixCapDecodeAndBounds();
  entryWords();
  routeProgram();
  routeSplitDp();
  routeRollback();
  msiReArm();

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
    // strays count and the probe expiry never lands on a live phase
    pianowifi::Msix m;
    m.begin(true, 0);
    for (unsigned i = 0; i < 5; ++i) m.stray(0);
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
  std::printf("msix_host: %u checks passed\n", checks);
  return 0;
}
