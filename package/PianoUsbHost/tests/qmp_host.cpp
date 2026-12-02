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
//     the release needs the DP holder gone first.
//   The wiring itself (piano-usbhost-qmp-init, default 0) lives in PianoUsbHost.cpp: with the argument absent or 0 the bring-up is
//   never called and the UTMI loan's register journal is byte-identical to 0336225a - the model here would see zero stores.
//   c++ -std=c++20 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -I.. -I../../PianoDwc3 qmp_host.cpp -o /tmp/qmp_host && /tmp/qmp_host
#include "QmpPhy.h"
#include "../../include/PianoUsbComboLease.h"
#include <cstdio>
#include <cstring>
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
    if (pa == kTcsrUsb3ClkRef) return ref ? 1u : 0u;
    if (pa >= kGcc && pa < kGcc + 0x100000) return glue ? gccWord(uint32_t(pa - kGcc)) : (kCbcrClkOff);
    if (pa == kQscratch + kQsGeneralCfg) return qsGeneral;
    if (pa == kQscratch + kQscratchExtraInp) return extraInp;
    if (pa >= kQmp && pa < kQmp + kQmpBytes) {
      const uint64_t off = pa - kQmp;
      if (off == kPcs + kPcsStatus1) {
        const bool ready = started && timeUs - startedAt >= lockAfterUs;
        return ready ? 0 : kPcsPhyStatus;
      }
      const auto it = qmp.find(pa);
      return it == qmp.end() ? 0 : it->second;
    }
    return 0;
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
  CHECK(lease.releaseUsb3(true));
  CHECK(lease.claimUsb2Host());
  CHECK(!lease.claimUsb3(false));        // the UTMI host locks the PIPE at UTMI
  lease.releaseUsb2Host();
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
  if (failures) {
    std::printf("qmp_host: %d failure(s)\n", failures);
    return 1;
  }
  std::printf("qmp_host: all passed\n");
  return 0;
}
