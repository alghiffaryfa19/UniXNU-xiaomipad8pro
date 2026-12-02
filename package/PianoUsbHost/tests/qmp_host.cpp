// SPDX-License-Identifier: GPL-2.0-or-later
// Host test of PianoUsbHost's opt-in QMP USB3 (SuperSpeed) bring-up (QmpPhy.h) against a register model of the GCC gates, the
// TCSR reference, QSCRATCH and the PHY itself:
//   - the bring-up in both Type-C orientations: the exact DP_COM sequence (TYPEC_CTRL mux + value per orientation, PHY_MODE_CTRL
//     USB3-only, the software resets and their release), the sm8750 word lists into serdes 0x1000 / tx 0x1400,0x1800 /
//     rx 0x1600,0x1a00 / pcs 0x1e00 / pcs_usb 0x2100 (the lane-marked PI_QEC_CTRL words to their banks), the PCS start bits and
//     the PHYSTATUS poll to clear, then the real PIPE (pipe mux 0x39070 -> the PHY, the UTMI selects off, EXTRA_INP 0x1e4
//     SS_DISABLE clear);
//   - the gates: nothing stored with the core unclocked, no GCC/QSCRATCH store unless the glue clocks read on right before it, no
//     QMP store unless the PHY's own power/clock gate reads on too (a clock dropped mid-bring-up stops the sequence before the
//     store: K:7dffd78b342d; the violations list stays empty because nothing was written);
//   - the bounded ready poll and its fail-safe: a PHY that never locks is unwound to the plain UTMI loan (PCS power-off, the pipe
//     mux back to TCXO, UTMI-as-PIPE, SS_DISABLE set) within the 10 ms bound, and the session may go on on UTMI;
//   - the teardown after a successful session puts the core back on the UTMI loan's footing (PianoDwc3's takeover stance);
//   - the lease word's coexistence: a USB3 route excludes DP4 and the UTMI host, a DP2 dock pins the same-orientation route, and
//     the release needs the DP holder gone first;
//   - the P1 closings' state machine and safety: the loan worker's single-claim bookkeeping with the orientation recorded at
//     claim time and a refused release kept (QmpLoanLease), the teardown's admission (the xHCI's confirmed stop first, a DP2 pin
//     deferring, only a confirmed power-down before the reclaim), the caller's xHCI gate (start only on a locked PHY or a
//     verified UTMI unwind), and the gating of every MMIO read and every poll iteration (a clock dropped before a read or
//     mid-poll stops the sequence before the access).
//   The wiring itself (piano-usbhost-qmp-init, default 0) lives in PianoUsbHost.cpp: with the argument absent or 0 the bring-up is
//   never called and the UTMI loan's register journal is byte-identical to 0336225a - the model here would see zero stores.
//   c++ -std=c++20 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -I.. -I../../PianoDwc3 qmp_host.cpp -o /tmp/qmp_host && /tmp/qmp_host
#include "QmpPhy.h"
#include "../../include/PianoUsbComboLease.h"
#include <cstdio>
#include <cstring>
#include <functional>
#include <map>
#include <utility>
#include <vector>

using namespace pianousbhost;
static int failures;
#define CHECK(c) do { if (!(c)) { std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++failures; } } while (0)

namespace {

using namespace pianohw;
using Journal = std::vector<std::pair<uint64_t, uint32_t>>;

// GCC + TCSR + QSCRATCH + the QMP window. glueOn: the five clocks of the core (USB30 GDSC, master, sleep, cfg_noc, aggre AXI).
// phyOn: the USB3 PHY GDSC and its aux/com_aux branches. lockAfterUs: the PHYSTATUS bit clears after this much simulated time
// past the PCS start (0: never).
struct QmpModel {
  bool glue = true;   // all five core clocks on
  int dropGlueAfterStores = -1;
  int dropPhyAfterStores = -1;   // the com_aux branch goes off after this many stores (the PHY's own gate drops, the glue holds)
  bool phyGdsc = false, aux = false, comAux = false, pipe = false, ref = false;
  uint32_t pipeMux = kPipeMuxTcxo;
  uint32_t bcrUsb3 = 0, bcrDp = 0;
  uint32_t qsGeneral = kQsPipeUtmiClkSel | kQsPipe3PhystatusSw, extraInp = kQscratchSsDisable;
  uint32_t lockAfterUs = 4000;   // the ready poll passes
  std::map<uint64_t, uint32_t> qmp;
  Journal stores;
  std::vector<std::string> violations;
  std::map<uint64_t, unsigned> reads;            // every MMIO read, per address (the gated reads are visible here)
  std::function<bool(uint64_t)> dropOnRead;      // the clocks drop right after this read returns (the value is still delivered)
  unsigned stores_ = 0;
  uint64_t timeUs = 0;
  bool started = false;          // the PCS start bits were written
  uint64_t startedAt = 0;

  uint32_t gccWord(uint32_t off) const
  {
    using pianohw::kGcc;
    if (off == kGccUsb3PhyGdsc) return phyGdsc ? kGdscPwrOn : kGdscSwCollapse;
    if (off == kGccUsb3PhyAux) return aux ? kCbcrClkEnable : kCbcrClkOff;
    if (off == kGccUsb3PhyComAux) return comAux ? kCbcrClkEnable : kCbcrClkOff;
    if (off == kGccUsb3PhyPipe) return pipe ? kCbcrClkEnable : kCbcrClkOff;
    if (off == kGccUsb3PhyPrimBcr) return bcrUsb3;
    if (off == kGccUsb3DpPhyPrimBcr) return bcrDp;
    if (off == kGccUsb3PhyPipeMux) return pipeMux;
    return kCbcrClkEnable;   // the core's five clocks when glue is on
  }
  uint32_t rd(uint64_t pa)
  {
    using pianohw::kGcc;
    ++reads[pa];
    uint32_t v = 0;
    if (pa == kTcsrUsb3ClkRef) v = ref ? 1u : 0u;
    else if (pa >= kGcc && pa < kGcc + 0x100000) v = glue ? gccWord(uint32_t(pa - kGcc)) : (kCbcrClkOff);
    else if (pa == kQscratch + kQsGeneralCfg) v = qsGeneral;
    else if (pa == kQscratch + kQscratchExtraInp) v = extraInp;
    else if (pa >= kQmp && pa < kQmp + kQmpBytes) {
      const uint64_t off = pa - kQmp;
      if (off == kPcs + kPcsStatus1) {
        const bool ready = started && timeUs - startedAt >= lockAfterUs;
        v = ready ? 0 : kPcsPhyStatus;
      } else {
        const auto it = qmp.find(pa);
        v = it == qmp.end() ? 0 : it->second;
      }
    }
    // The hook fires after the value is delivered: this read still sees the real bus, the next gate check sees the drop.
    if (dropOnRead && dropOnRead(pa)) {
      dropOnRead = nullptr;
      glue = false;
    }
    return v;
  }
  void wr(uint64_t pa, uint32_t v)
  {
    using pianohw::kGcc;
    ++stores_;
    stores.push_back({pa, v});
    if (!glue) {
      violations.push_back("a store with the glue clocks off (K:7dffd78b342d)");
      return;
    }
    if (pa == kTcsrUsb3ClkRef) {
      ref = (v & 1u) != 0;
      return;
    }
    if (pa >= kGcc && pa < kGcc + 0x100000) {
      const uint32_t off = uint32_t(pa - kGcc);
      // The GDSC powers up when SW_COLLAPSE reads clear (PWR_ON is its status); a branch comes on with its enable bit.
      if (off == kGccUsb3PhyGdsc) phyGdsc = !(v & kGdscSwCollapse);
      else if (off == kGccUsb3PhyAux) aux = (v & kCbcrClkEnable) != 0;
      else if (off == kGccUsb3PhyComAux) comAux = (v & kCbcrClkEnable) != 0;
      else if (off == kGccUsb3PhyPipe) pipe = (v & kCbcrClkEnable) != 0;
      else if (off == kGccUsb3PhyPrimBcr) bcrUsb3 = v;
      else if (off == kGccUsb3DpPhyPrimBcr) bcrDp = v;
      else if (off == kGccUsb3PhyPipeMux) pipeMux = v & 3u;
      if (dropGlueAfterStores > 0 && --dropGlueAfterStores == 0) glue = false;
      if (dropPhyAfterStores > 0 && --dropPhyAfterStores == 0) comAux = false;
      return;
    }
    if (pa == kQscratch + kQsGeneralCfg) {
      qsGeneral = v;
      if (dropGlueAfterStores > 0 && --dropGlueAfterStores == 0) glue = false;
      if (dropPhyAfterStores > 0 && --dropPhyAfterStores == 0) comAux = false;
      return;
    }
    if (pa == kQscratch + kQscratchExtraInp) {
      extraInp = v;
      if (dropGlueAfterStores > 0 && --dropGlueAfterStores == 0) glue = false;
      if (dropPhyAfterStores > 0 && --dropPhyAfterStores == 0) comAux = false;
      return;
    }
    if (pa >= kQmp && pa < kQmp + kQmpBytes) {
      if (!phyGdsc || !aux || !comAux) violations.push_back("a QMP store with the PHY unpowered/unclocked");
      qmp[pa] = v;
      if (dropGlueAfterStores > 0 && --dropGlueAfterStores == 0) glue = false;
      if (dropPhyAfterStores > 0 && --dropPhyAfterStores == 0) comAux = false;
      if (pa - kQmp == kPcs + kPcsStart) {
        started = (v & (kPcsSerdesStart | kPcsStartBit)) == (kPcsSerdesStart | kPcsStartBit);
        startedAt = timeUs;
      }
      return;
    }
    violations.push_back("a store outside the modelled blocks");
  }
  void delayUs(uint32_t us) { timeUs += us; }
  void sleepMs(uint32_t ms) { timeUs += uint64_t(ms) * 1000; }
  bool glueClocked() const { return glue; }
};

struct Hal {
  QmpModel &m;
  uint32_t rd(uint64_t pa) { return m.rd(pa); }
  void wr(uint64_t pa, uint32_t v) { m.wr(pa, v); }
  void delayUs(uint32_t us) { m.delayUs(us); }
  void sleepMs(uint32_t ms) { m.sleepMs(ms); }
  bool glueClocked() const { return m.glueClocked(); }
};

// The first store to pa (0 when none), or the nth store to it.
uint32_t stored(const Journal &j, uint64_t pa, unsigned nth = 0)
{
  unsigned seen = 0;
  for (const auto &s : j)
    if (s.first == pa) {
      if (seen++ == nth) return s.second;
    }
  return 0;
}
unsigned countStores(const Journal &j, uint64_t lo, uint64_t hi)
{
  unsigned n = 0;
  for (const auto &s : j) n += s.first >= lo && s.first < hi;
  return n;
}

QmpModel fresh()
{
  QmpModel m;
  m.phyGdsc = m.aux = m.comAux = m.pipe = m.ref = false;   // the PHY fully off, the core's clocks on
  return m;
}

void testNormalOrientation()
{
  QmpModel m = fresh();
  Hal h{m};
  const QmpUpResult r = qmpUp(h, false);
  CHECK(r.ok && !r.fallback && r.tried && m.violations.empty());
  CHECK(r.gdscWasOff && r.auxWasOff && r.comAuxWasOff && r.refWasOff && r.bcrPulsed);
  CHECK(m.phyGdsc && m.aux && m.comAux && m.ref);
  // The BCRs pulsed: asserted then deasserted.
  CHECK(stored(m.stores, pianohw::kGcc + kGccUsb3PhyPrimBcr, 0) & kBcrReset);
  CHECK(stored(m.stores, pianohw::kGcc + kGccUsb3PhyPrimBcr, 1) == 0);
  CHECK(stored(m.stores, pianohw::kGcc + kGccUsb3DpPhyPrimBcr, 0) & kBcrReset);
  CHECK(stored(m.stores, pianohw::kGcc + kGccUsb3DpPhyPrimBcr, 1) == 0);
  // The DP_COM sequence (USB3-only): power-down, both resets to software, the orientation select without the reverse bit,
  // the mode, the USB3 reset released, SWI/SW_RESET clear, the PCS powered down.
  CHECK(stored(m.stores, kQmp + kDpComPowerDown) & kSwPwrdn);
  const uint32_t ovrdSet = stored(m.stores, kQmp + kDpComResetOvrd, 0);
  CHECK((ovrdSet & (kSwDpPhyResetMux | kSwDpPhyReset | kSwUsb3PhyResetMux | kSwUsb3PhyReset)) ==
        (kSwDpPhyResetMux | kSwDpPhyReset | kSwUsb3PhyResetMux | kSwUsb3PhyReset));
  CHECK(stored(m.stores, kQmp + kDpComTypec) == kTypecPortSelectMux);
  CHECK(r.typec == kTypecPortSelectMux);
  CHECK(stored(m.stores, kQmp + kDpComPhyMode) == kPhyModeUsb3 && r.phyMode == kPhyModeUsb3);
  const uint32_t ovrdClr = stored(m.stores, kQmp + kDpComResetOvrd, 1);
  CHECK((ovrdClr & (kSwUsb3PhyResetMux | kSwUsb3PhyReset)) == 0 && (ovrdClr & (kSwDpPhyResetMux | kSwDpPhyReset)));
  CHECK((stored(m.stores, kQmp + kDpComSwi) & 3u) == 0);
  CHECK((stored(m.stores, kQmp + kDpComSwReset) & 1u) == 0);
  CHECK(stored(m.stores, kQmp + kPcs + kPcsPowerDown) & kSwPwrdn);
  // The word lists, at the v8 bases, with the lane-marked words on their banks.
  CHECK(stored(m.stores, kQmp + kUsb3Serdes + 0x03c) == 0x01);   // HSCLK_SEL_1
  CHECK(stored(m.stores, kQmp + kUsb3Serdes + 0x110) == 0x1a);   // SYSCLK_EN_SEL
  CHECK(stored(m.stores, kQmp + kUsb3Serdes + 0x1b4) == 0x0c);   // ADDITIONAL_MISC
  CHECK(stored(m.stores, kQmp + kUsb3Txa + 0x0e4) == 0x21);      // PI_QEC_CTRL lane 1
  CHECK(stored(m.stores, kQmp + kUsb3Txb + 0x0e4) == 0x05);      // PI_QEC_CTRL lane 2
  CHECK(stored(m.stores, kQmp + kUsb3Txa + 0x084) == 0xf5 && stored(m.stores, kQmp + kUsb3Txb + 0x084) == 0xf5);
  CHECK(stored(m.stores, kQmp + kUsb3Rxa + 0x1e4) == 0x14 && stored(m.stores, kQmp + kUsb3Rxb + 0x1e4) == 0x14);
  CHECK(stored(m.stores, kQmp + kPcs + 0x188) == 0x55);          // RX_SIGDET_LVL of the PCS list
  CHECK(stored(m.stores, kQmp + kPcs + 0x0dc) == 0x21);          // REFGEN_REQ_CONFIG1
  CHECK(stored(m.stores, kQmp + kUsb3PcsUsb + 0x018) == 0xf8);   // LFPS_DET_HIGH_COUNT_VAL
  CHECK(r.tableWords == kQmpUsb3SerdesCount + kQmpUsb3TxCount + kQmpUsb3RxCount + kQmpUsb3PcsCount + kQmpUsb3PcsUsbCount);
  CHECK(r.tableWords == 117);
  CHECK(countStores(m.stores, kQmp + kUsb3Serdes, kQmp + kUsb3Serdes + 0x200) == kQmpUsb3SerdesCount);
  CHECK(countStores(m.stores, kQmp + kUsb3Txa, kQmp + kUsb3Txa + 0x200) == 10);    // 9 both-lane + PI_QEC lane 1
  CHECK(countStores(m.stores, kQmp + kUsb3Txb, kQmp + kUsb3Txb + 0x200) == 10);
  CHECK(countStores(m.stores, kQmp + kUsb3Rxa, kQmp + kUsb3Rxa + 0x200) == kQmpUsb3RxCount);
  CHECK(countStores(m.stores, kQmp + kUsb3Rxb, kQmp + kUsb3Rxb + 0x200) == kQmpUsb3RxCount);
  // Start and the poll; then the real PIPE.
  CHECK((stored(m.stores, kQmp + kPcs + kPcsStart) & (kPcsSerdesStart | kPcsStartBit)) == (kPcsSerdesStart | kPcsStartBit));
  CHECK(r.pcsStatus1 == kPcsPhyStatus);   // read before the poll: the PHY not ready yet
  CHECK(m.pipeMux == kPipeMuxPhy && r.pipeMux == kPipeMuxPhy);
  CHECK(m.pipe);   // the pipe branch was switched on
  CHECK((m.qsGeneral & (kQsPipeUtmiClkSel | kQsPipe3PhystatusSw)) == 0);   // the hardware pipe selected
  CHECK(!(m.extraInp & kQscratchSsDisable) && !(r.extraInp & kQscratchSsDisable));
  CHECK(m.violations.empty() && m.glue);
}

void testFlippedOrientation()
{
  QmpModel m = fresh();
  Hal h{m};
  const QmpUpResult r = qmpUp(h, true);
  CHECK(r.ok && r.flipped);
  CHECK(stored(m.stores, kQmp + kDpComTypec) == (kTypecPortSelectMux | kTypecPortSelectVal));
  CHECK(m.qmp[kQmp + kDpComTypec] == (kTypecPortSelectMux | kTypecPortSelectVal));
  // qmpOrientation's own reading of the written word: reverse.
  CHECK(qmpOrientation(m.qmp[kQmp + kDpComTypec]) == 2);
}

void testTeardown()
{
  QmpModel m = fresh();
  Hal h{m};
  CHECK(qmpUp(h, false).ok);
  m.stores.clear();
  const QmpDownResult d = qmpDown(h);
  CHECK(d.ok && m.violations.empty());
  // Linux's usb_power_off: SW_RESET set, the start bits cleared, the PCS power-down released.
  CHECK(stored(m.stores, kQmp + kPcs + kPcsSwReset) & 1u);
  CHECK((d.pcsStart & (kPcsSerdesStart | kPcsStartBit)) == 0);
  CHECK((d.pcsPowerDown & kSwPwrdn) == 0);
  // The pipe back to TCXO, UTMI-as-PIPE selected again, SS_DISABLE set: PianoDwc3's takeover stance.
  CHECK(d.pipeMux == kPipeMuxTcxo && m.pipeMux == kPipeMuxTcxo);
  CHECK(utmiAsPipeBits(d.qsGeneral) && (m.qsGeneral & kQsPipeUtmiClkSel) && (m.qsGeneral & kQsPipe3PhystatusSw));
  CHECK((d.extraInp & kQscratchSsDisable) != 0 && (m.extraInp & kQscratchSsDisable) != 0);
}

void testTimeoutFallback()
{
  QmpModel m = fresh();
  m.lockAfterUs = 0xffffffffu;   // the PHY never locks
  Hal h{m};
  const QmpUpResult r = qmpUp(h, false);
  CHECK(!r.ok && r.fallback && !r.tried);   // unwound: the caller owes nothing
  CHECK(r.lockUs == kQmpLockTimeoutUs);     // the poll stayed inside its bound
  // The unwind put the core back on the UTMI loan's footing and left no live SuperSpeed state.
  CHECK(m.pipeMux == kPipeMuxTcxo);
  CHECK(utmiAsPipeBits(m.qsGeneral));
  CHECK((m.extraInp & kQscratchSsDisable) != 0);
  CHECK((m.qmp[kQmp + kPcs + kPcsStart] & (kPcsSerdesStart | kPcsStartBit)) == 0);
  CHECK((m.qmp[kQmp + kPcs + kPcsPowerDown] & kSwPwrdn) == 0);
  CHECK((m.qmp[kQmp + kPcs + kPcsSwReset] & 1u) != 0);
  CHECK(m.violations.empty());
  // A down after the unwind (a defensive caller) is harmless: idempotent stores, the UTMI footing preserved.
  const QmpDownResult d = qmpDown(h);
  CHECK(d.ok && m.pipeMux == kPipeMuxTcxo && utmiAsPipeBits(m.qsGeneral) && (m.extraInp & kQscratchSsDisable));
  CHECK(m.violations.empty());
}

void testClockDrop()
{
  // A clock that drops right before a store stops the sequence before the store: the journal shows the refusal, no violation.
  {
    QmpModel m = fresh();
    m.dropGlueAfterStores = 4;   // the clkref store (4th) lands, then the clocks die: the BCR store is refused
    Hal h{m};
    const QmpUpResult r = qmpUp(h, false);
    CHECK(!r.ok && !r.fallback && r.tried);
    CHECK(m.violations.empty());
    CHECK(std::strstr(r.why, "clocks read off") != nullptr);
  }
  {
    QmpModel m = fresh();
    m.dropGlueAfterStores = 30;   // inside the DP_COM/word-list sequence
    Hal h{m};
    const QmpUpResult r = qmpUp(h, false);
    CHECK(!r.ok && m.violations.empty());
  }
  // A QMP-window store needs the PHY's own gate too: with the glue on but the PHY's com_aux dropped, nothing reaches the window.
  {
    QmpModel m = fresh();
    m.dropPhyAfterStores = 8;   // com_aux goes off right before the DP_COM sequence: the first PHY-window store is refused
    Hal h{m};
    const QmpUpResult r = qmpUp(h, false);
    CHECK(!r.ok && m.violations.empty());
    CHECK(countStores(m.stores, kQmp + kUsb3Serdes, kQmp + kUsb3Serdes + 0x200) == 0);   // no word list was started
  }
  // The teardown refuses too.
  {
    QmpModel m = fresh();
    Hal h{m};
    CHECK(qmpUp(h, false).ok);
    m.glue = false;
    m.stores.clear();
    const QmpDownResult d = qmpDown(h);
    CHECK(!d.ok && m.stores.empty() && m.violations.empty());
  }
}

void testLeaseCoexistence()
{
  PianoUsbComboLease lease;
  // The USB3 route holds the PIPE: it excludes the UTMI host loan and DP4.
  CHECK(lease.claimUsb3(false));
  CHECK(!lease.claimUsb2Host());
  CHECK(!lease.claimDp(false, false));   // DP4 while a USB3 route exists
  CHECK(!lease.claimDp(false, true));
  CHECK(!lease.claimUsb3(false));        // a second USB3 route
  // A DP2 dock pins the existing same-orientation route and releases it on return.
  CHECK(lease.claimDp(true, false));
  CHECK(!lease.releaseUsb3(false));      // the route is pinned for the whole DP lease
  lease.releaseDp(false);                // DP returns without the borrow: the route stays ours
  CHECK(lease.word() & 3u);
  CHECK(lease.releaseUsb3(false));
  CHECK(!(lease.word() & 3u));
  // Normal -> flipped routes are distinct words; the release must name its orientation.
  CHECK(lease.claimUsb3(true));
  CHECK(!lease.releaseUsb3(false));
  CHECK(lease.releaseUsb3(true));
  CHECK(!(lease.word() & 3u));
  // DP4 first: no USB3 at all until the DP lease is gone; then the route is ours and the UTMI host is refused again.
  CHECK(lease.claimDp(false, true));
  CHECK(!lease.claimUsb3(true));
  lease.releaseDp(false);
  CHECK(lease.claimUsb3(true));
  CHECK(!lease.claimUsb2Host());
  CHECK(!(lease.word() & PianoUsbComboLease::kUsb2Host));   // the refused claim left no bit: never both claims in sequence
  CHECK(lease.releaseUsb3(true));
  CHECK(lease.claimUsb2Host());
  CHECK(!lease.claimUsb3(false));        // the UTMI host locks the PIPE at UTMI
  lease.releaseUsb2Host();
}

// P1-1: the loan worker's bookkeeping (QmpLoanLease): exactly one claim per pass, the orientation recorded the moment the claim
// lands, a refused release keeps the claim.
void testSingleLeaseClaim()
{
  {
    // A successful USB3 claim is never followed by a second claim on the word, and the recorded (normal) orientation releases.
    PianoUsbComboLease word;
    QmpLoanLease hold;
    CHECK(hold.claimUsb3(word, false));
    CHECK(word.word() == 1u);
    CHECK(hold.claimUsb2Host(word));                          // the pass's next question: answered by the held route...
    CHECK(!(word.word() & PianoUsbComboLease::kUsb2Host));    // ...without the word ever gaining the UTMI host bit
    CHECK(hold.releaseUsb3(word));                            // the recorded orientation (normal) releases
    CHECK(!hold.usb3 && !(word.word() & 3u));
    hold.releaseUsb2Host(word);
    CHECK(!word.word());
  }
  {
    // The flipped claim: the recorded orientation (2, reverse) releases - releasing the other orientation would refuse and leak.
    PianoUsbComboLease word;
    QmpLoanLease hold;
    CHECK(hold.claimUsb3(word, true));
    CHECK(hold.flipped == 2 && hold.usb3 && word.word() == 2u);
    CHECK(hold.releaseUsb3(word));
    CHECK(!word.word());
  }
  {
    // A claim that lands but whose loan never begins still releases with the recorded bit (no leak).
    PianoUsbComboLease word;
    QmpLoanLease hold;
    CHECK(hold.claimUsb3(word, true));
    CHECK(hold.claimUsb2Host(word));                          // the held route answers the pass without a second claim
    CHECK(!(word.word() & PianoUsbComboLease::kUsb2Host));
    CHECK(hold.releaseUsb3(word));
    CHECK(!word.word());
  }
  {
    // A DP2 dock pins the route: the release is refused and the worker's claim stays ours; when DP lets go, the recorded
    // orientation releases.
    PianoUsbComboLease word;
    QmpLoanLease hold;
    CHECK(hold.claimUsb3(word, true));
    CHECK(word.claimDp(true, true));                          // the dock pins the same-orientation route
    CHECK(!hold.releaseUsb3(word));                           // the word refuses the release
    CHECK(hold.usb3 && (word.word() & 3u) == 2u);             // the local claim is kept, the route still ours
    word.releaseDp(false);                                    // DP returns without the borrow
    CHECK(hold.releaseUsb3(word));                            // the recorded (flipped) orientation releases
    CHECK(!hold.usb3 && !word.word());
  }
  {
    // The plain UTMI loan: one claim; the word refuses a USB3 route beside it, and a refused USB3 claim falls to the host bit.
    PianoUsbComboLease word;
    QmpLoanLease hold;
    CHECK(hold.claimUsb2Host(word));
    CHECK(word.word() == PianoUsbComboLease::kUsb2Host);
    CHECK(!hold.claimUsb3(word, false));
    CHECK(!hold.usb3 && !(word.word() & 3u));
    hold.releaseUsb2Host(word);
    word.claimDp(false, false);                               // DP4 holds the PHY: the USB3 claim refuses
    CHECK(!hold.claimUsb3(word, false));
    CHECK(hold.claimUsb2Host(word));                          // the fallback: the UTMI host claims the PIPE
    CHECK(word.word() == (PianoUsbComboLease::kDp | PianoUsbComboLease::kUsb2Host));
    hold.releaseUsb2Host(word);
    word.releaseDp(false);
    CHECK(!word.word());
  }
}

// P1-2/P1-5a: the teardown's admission (qmpDownAdmission) and its gates; a failed qmpDown is retryable once the clocks return.
void testTeardownAdmission()
{
  constexpr uint32_t kDp = PianoUsbComboLease::kDp, kUsb2Host = PianoUsbComboLease::kUsb2Host, kUsb3Mask = PianoUsbComboLease::kUsb3Mask;
  CHECK(qmpDownAdmission(false, 0) == QmpDownAdmission::holdStop);          // an unconfirmed xHCI stop: no PHY store at all
  CHECK(qmpDownAdmission(false, kDp | 1u) == QmpDownAdmission::holdStop);
  CHECK(qmpDownAdmission(true, 0) == QmpDownAdmission::admit);
  CHECK(qmpDownAdmission(true, kUsb2Host) == QmpDownAdmission::admit);      // the UTMI bit does not pin the route
  CHECK(qmpDownAdmission(true, kDp) == QmpDownAdmission::admit);            // DP4 without a route: nothing pins
  CHECK(qmpDownAdmission(true, kDp | 1u) == QmpDownAdmission::holdPin);     // DP2 pins the normal route
  CHECK(qmpDownAdmission(true, kDp | 2u) == QmpDownAdmission::holdPin);     // ...and the flipped one
  CHECK(qmpTeardownPinnedByDp(kDp | kUsb3Mask) && !qmpTeardownPinnedByDp(kUsb3Mask) && !qmpTeardownPinnedByDp(kDp));
  // The reclaim gate after the power-down: only a confirmed teardown lets backToDevice run.
  {
    QmpModel m = fresh();
    Hal h{m};
    CHECK(qmpUp(h, false).ok);
    m.glue = false;
    m.stores.clear();
    CHECK(!qmpDown(h).ok);                     // refused: the caller keeps tried and holds (no reclaim)
    m.glue = true;
    const QmpDownResult d = qmpDown(h);        // the clocks back: the owed teardown completes
    CHECK(d.ok && m.violations.empty());
    CHECK(m.pipeMux == kPipeMuxTcxo && utmiAsPipeBits(m.qsGeneral) && (m.extraInp & kQscratchSsDisable));
  }
}

// P1-3: the caller's xHCI gate (qmpXhciAllowed) - the xHCI starts only on a locked PHY or a verified UTMI unwind.
void testXhciGate()
{
  CHECK(!qmpXhciAllowed(QmpUpResult{}));   // a refused bring-up (nothing written, nothing verified) starts no xHCI either
  {
    QmpModel m = fresh();
    Hal h{m};
    const QmpUpResult r = qmpUp(h, false);
    CHECK(r.ok && qmpXhciAllowed(r));
  }
  {
    // A PHY that never locks, really unwound: the verified UTMI fallback lets the session go on at high speed.
    QmpModel m = fresh();
    m.lockAfterUs = 0xffffffffu;
    Hal h{m};
    const QmpUpResult r = qmpUp(h, false);
    CHECK(r.fallback && !r.tried && qmpXhciAllowed(r));
  }
  {
    // A refused bring-up (the clocks already off at the entry): nothing written, no fallback declared: the session aborts.
    QmpModel m = fresh();
    m.glue = false;
    Hal h{m};
    const QmpUpResult r = qmpUp(h, false);
    CHECK(!r.ok && !r.fallback && !r.tried && m.stores.empty());
    CHECK(!qmpXhciAllowed(r));
  }
  {
    // A non-fallback init failure (the clocks dropped mid-sequence): programmed-but-unconfirmed, the xHCI must not start.
    QmpModel m = fresh();
    m.dropGlueAfterStores = 30;
    Hal h{m};
    const QmpUpResult r = qmpUp(h, false);
    CHECK(!r.ok && !r.fallback && r.tried && m.violations.empty());
    CHECK(!qmpXhciAllowed(r));
  }
  {
    // A timeout whose unwind does not verify (the clocks drop on the unwind's first read): no fallback, tried stays, hold.
    QmpModel m = fresh();
    m.lockAfterUs = 0xffffffffu;
    m.dropOnRead = [&m](uint64_t pa) { return pa == (kQmp + kPcs + kPcsSwReset) && m.reads.at(pa) == 2; };
    Hal h{m};
    const QmpUpResult r = qmpUp(h, false);
    CHECK(!r.ok && !r.fallback && r.tried && m.violations.empty());
    CHECK(!qmpXhciAllowed(r));
    CHECK((m.qmp[kQmp + kPcs + kPcsStart] & (kPcsSerdesStart | kPcsStartBit)) == (kPcsSerdesStart | kPcsStartBit));  // not unwound
    CHECK(!(m.qmp[kQmp + kPcs + kPcsSwReset] & 1u));                                                                 // the unwind's store refused
  }
}

// P1-4: every MMIO read and every poll iteration behind the gates - a clock that drops before a read stops the sequence
// before the access, a drop mid-poll stops the poll at once (no unwind attempted, no further QMP read).
void testGatedReads()
{
  {
    // The drop fires on the BCR read: the read is gated, the store never happens.
    QmpModel m = fresh();
    m.dropOnRead = [](uint64_t pa) { return pa == pianohw::kGcc + kGccUsb3PhyPrimBcr; };
    Hal h{m};
    const QmpUpResult r = qmpUp(h, false);
    CHECK(!r.ok && !r.fallback && r.tried && !r.bcrPulsed && m.violations.empty());
    CHECK(std::strstr(r.why, "BCR read") != nullptr);
    CHECK(countStores(m.stores, pianohw::kGcc + kGccUsb3PhyPrimBcr, pianohw::kGcc + kGccUsb3PhyPrimBcr + 4) == 0);
    CHECK(m.reads[kQmp + kDpComPowerDown] == 0);              // nothing past the refusal point was read
    CHECK(m.reads[kQmp + kDpComTypec] == 0);
  }
  {
    // The drop fires on the DP_COM power-down's RMW read: no power-down store, the rest of the chain never runs.
    QmpModel m = fresh();
    m.dropOnRead = [](uint64_t pa) { return pa == kQmp + kDpComPowerDown; };
    Hal h{m};
    const QmpUpResult r = qmpUp(h, false);
    CHECK(!r.ok && !r.fallback && r.tried && m.violations.empty());
    CHECK(countStores(m.stores, kQmp + kDpComPowerDown, kQmp + kDpComPowerDown + 4) == 0);
    CHECK(stored(m.stores, kQmp + kDpComTypec) == 0);         // no store after the refused read
    CHECK(countStores(m.stores, kQmp + kUsb3Serdes, kQmp + kUsb3Serdes + 0x200) == 0);   // no word list was started
  }
  {
    // A PHY that never locks and a drop in the poll: the poll stops at once (clock-lost, before its bound), no unwind runs.
    QmpModel m = fresh();
    m.lockAfterUs = 0xffffffffu;
    m.dropOnRead = [&m](uint64_t pa) { return pa == (kQmp + kPcs + kPcsStatus1) && m.reads.at(pa) == 2; };
    Hal h{m};
    const QmpUpResult r = qmpUp(h, false);
    CHECK(!r.ok && !r.fallback && r.tried && m.violations.empty());
    CHECK(std::strstr(r.why, "PHYSTATUS poll") != nullptr);
    CHECK(r.lockUs < kQmpLockTimeoutUs);                      // the poll stopped early: the clock loss, not the bound
    CHECK((m.qmp[kQmp + kPcs + kPcsStart] & (kPcsSerdesStart | kPcsStartBit)) == (kPcsSerdesStart | kPcsStartBit));  // no unwind ran
    CHECK(m.reads[kQmp + kPcs + kPcsSwReset] == 1);           // only the bring-up's own RMW read: the unwind never read
    CHECK(!(m.qmp[kQmp + kPcs + kPcsSwReset] & 1u));
  }
  {
    // The teardown's reads are gated too: a drop on its first RMW read stores nothing.
    QmpModel m = fresh();
    Hal h{m};
    CHECK(qmpUp(h, false).ok);
    m.stores.clear();
    m.dropOnRead = [](uint64_t pa) { return pa == kQmp + kPcs + kPcsSwReset; };
    const QmpDownResult d = qmpDown(h);
    CHECK(!d.ok && m.stores.empty() && m.violations.empty());
    CHECK(std::strstr(d.why, "PCS power-down") != nullptr);
    CHECK((m.qmp[kQmp + kPcs + kPcsStart] & (kPcsSerdesStart | kPcsStartBit)) != 0);   // nothing was powered down
  }
}

}  // namespace

int main()
{
  testNormalOrientation();
  testFlippedOrientation();
  testTeardown();
  testTimeoutFallback();
  testClockDrop();
  testLeaseCoexistence();
  testSingleLeaseClaim();
  testTeardownAdmission();
  testXhciGate();
  testGatedReads();
  if (failures) {
    std::printf("qmp_host: %d failure(s)\n", failures);
    return 1;
  }
  std::printf("qmp_host: all passed\n");
  return 0;
}
