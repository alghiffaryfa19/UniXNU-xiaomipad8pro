// SPDX-License-Identifier: GPL-2.0-or-later
// PianoUsbHost: the SM8750 QMP combo PHY's USB3 (5 Gbit/s SuperSpeed) bring-up and teardown, strictly opt-in behind
// piano-usbhost-qmp-init=1 (default 0: the UTMI-as-PIPE loan stays byte-identical, nothing here is called). Portable (host tests in
// tests/qmp_host.cpp against a register model of GCC, QSCRATCH and the PHY): every access goes through the XhciHost Hal
// (rd, wr, delayUs, sleepMs, glueClocked). The specification is behaviour only: Linux drivers/phy/qualcomm/phy-qcom-qmp-combo.c
// (qmp_combo_com_init / usb_power_on / usb_power_off for the v8 sm8750 configuration) and drivers/usb/dwc3/dwc3-qcom.c
// (select_utmi_clk, apply_usb_mode: the pipe selection and EXTRA_INP_REG), GPL-2.0, read, nothing copied; names and code are ours.
//
// The sequence (one "PianoUsbHost: qmp:" note group around it; every store behind its clock gate):
//   up:   the PHY power domain (GDSC 0x50018) and its aux/com_aux branches and TCSR clkref on; both BCRs (0x50000/0x50008) pulsed;
//         DP_COM powered down, both resets to software, TYPEC_CTRL = port-select mux + (reverse ? value) from the Type-C witness,
//         PHY_MODE_CTRL = USB3 only, the USB3 resets back to hardware, SWI/SW_RESET clear, PCS power-down; the word lists of
//         UsbHostHw.h into serdes 0x1000, tx 0x1400/0x1800, rx 0x1600/0x1a00, pcs 0x1e00, pcs_usb 0x2100 (sm8750 has no pcs_misc
//         table and no power-down delay); PCS SW_RESET clear, START_CONTROL bits 1:0, PCS_STATUS1.PHYSTATUS polled (200 us steps,
//         10 ms bound). Then the real PIPE: the pipe mux 0x39070 re-parented to the PHY (0) and its branch on, QSCRATCH
//         GENERAL_CFG back to the hardware pipe (the UTMI selects off, dwc3-qcom's select_utmi_clk(false) order) and
//         EXTRA_INP_REG (0x1e4) bit 5 SS_DISABLE cleared. A PHYSTATUS timeout unwinds everything (below) and the loan goes on
//         on UTMI: the fallback is the plain high-speed loan, never a dead SuperSpeed port.
//   down: PCS power-off (SW_RESET set, start bits clear, POWER_DOWN clear - Linux's usb_power_off), the pipe mux back to TCXO (2),
//         the UTMI-as-PIPE selects restored (XhciHost.h's selectUtmiAsPipe, each store behind the gate) and SS_DISABLE set - the
//         core on the same USB2-only footing PianoDwc3's takeover expects, before backToDevice restores the overrides.
// The clock rule is XhciHost.h's, extended to the new writes: a GCC/QSCRATCH store only right after glueClocked() read true, a
// PHY-window store only after the glue and the PHY's own power/clock gate (GDSC + aux + com_aux) re-read on. A clock that drops
// mid-bring-up stops the sequence before the store, exactly like a glue store (the K:7dffd78b342d pattern).
#pragma once
#include <stdint.h>
#include "XhciHost.h"

namespace pianousbhost {

constexpr uint32_t kQmpLockTimeoutUs = 10000, kQmpLockStepUs = 200;   // PHY_INIT_COMPLETE_TIMEOUT, 200 us steps (LNX)

struct QmpUpResult {
  bool ok = false;            // the PHY locked and the PIPE is the QMP's
  const char *why = "";
  bool tried = false;         // anything was written: the caller owes qmpDown before the device reclaim
  bool fallback = false;      // the PHY did not lock: unwound to the UTMI loan (the session may go on as plain high speed)
  bool flipped = false;
  bool gdscWasOff = false, auxWasOff = false, comAuxWasOff = false, refWasOff = false, bcrPulsed = false;
  uint32_t typec = 0, phyMode = 0, pipeMux = 0, pipeBranch = 0, extraInp = 0, qsGeneral = 0, pcsStatus1 = 0;
  unsigned stores = 0, glueStores = 0, tableWords = 0, lockUs = 0;
};

struct QmpDownResult {
  bool ok = false;
  const char *why = "";
  unsigned stores = 0, glueStores = 0;
  uint32_t pipeMux = 0, extraInp = 0, qsGeneral = 0, pcsStart = 0, pcsPowerDown = 0;
};

// The PHY's power/clock gate, re-read now (the survey's phyOn rule, from the Hal): true when the GDSC and aux/com_aux read on.
template <class Hal> bool qmpClocked(Hal &h)
{
  const auto gcc = [&](uint32_t off) { return h.rd(pianohw::kGcc + off); };
  return gdscOn(gcc(pianohw::kGccUsb3PhyGdsc)) && branchOn(gcc(pianohw::kGccUsb3PhyAux)) && branchOn(gcc(pianohw::kGccUsb3PhyComAux));
}

// A store behind the five-clock gate only (GCC and QSCRATCH), or behind the PHY's gate too (the QMP window).
// False: the clocks read off and nothing was stored (the caller unwinds; the test model counts it as a refusal, not a store).
template <class Hal> bool qmpStore(Hal &h, uint64_t pa, uint32_t v, QmpUpResult &r, bool phyWindow)
{
  if (!h.glueClocked()) return false;
  if (phyWindow && !qmpClocked(h)) return false;
  h.wr(pa, v);
  ++r.stores;
  return true;
}

// The real PIPE as the core's pipe clock (dwc3-qcom's select_utmi_clk(false), the same order as XhciHost.h's UTMI selection):
// the UTMI clock forced off, the two selects cleared, the UTMI clock back on, 100 us each step, every store behind the gate.
template <class Hal> bool selectRealPipe(Hal &h, unsigned &stores, unsigned &glueStores)
{
  using namespace pianohw;
  const uint64_t cfg = kQscratch + kQsGeneralCfg;
  const auto put = [&](uint32_t v, unsigned &counter) {
    if (!h.glueClocked()) return false;
    h.wr(cfg, v);
    ++stores;
    ++counter;
    return true;
  };
  if (!put(h.rd(cfg) | kQsPipeUtmiClkDis, glueStores)) return false;
  h.delayUs(100);
  if (!put(h.rd(cfg) & ~(kQsPipeUtmiClkSel | kQsPipe3PhystatusSw), glueStores)) return false;
  h.delayUs(100);
  return put(h.rd(cfg) & ~kQsPipeUtmiClkDis, glueStores);
}

namespace detail {
// The word lists of UsbHostHw.h, one store each. writeTable: a single block (serdes, pcs, pcs_usb). writeLaneTable: the same
// list to both lane banks (tx/rx), the lane-marked entries to their bank only.
template <class Hal> bool writeTable(Hal &h, uint64_t base, const QmpReg *table, unsigned count, QmpUpResult &r)
{
  for (unsigned i = 0; i < count; ++i) {
    if (!qmpStore(h, base + table[i].offset, table[i].value, r, true)) return false;
    ++r.tableWords;
  }
  return true;
}
template <class Hal> bool writeLaneTable(Hal &h, uint64_t first, uint64_t second, const QmpReg *table, unsigned count, QmpUpResult &r)
{
  for (unsigned i = 0; i < count; ++i) {
    const QmpReg &w = table[i];
    if (w.lane == 1) {
      if (!qmpStore(h, first + w.offset, w.value, r, true)) return false;
    } else if (w.lane == 2) {
      if (!qmpStore(h, second + w.offset, w.value, r, true)) return false;
    } else {
      if (!qmpStore(h, first + w.offset, w.value, r, true) || !qmpStore(h, second + w.offset, w.value, r, true)) return false;
    }
    ++r.tableWords;
  }
  return true;
}
}  // namespace detail

// Host mode is on (the switch done, the UTMI loan standing). flipped: the Type-C orientation witness (gpio61 high / the PMIC's
// CC2 / the UCSI bit). False with fallback: the loan continues on UTMI and the hardware is back where the switch found it.
template <class Hal> QmpUpResult qmpUp(Hal &h, bool flipped)
{
  using namespace pianohw;
  using pianohw::kGcc;
  QmpUpResult r;
  r.flipped = flipped;
  if (!h.glueClocked()) {
    r.why = "the core is not powered/clocked: nothing written";
    return r;
  }
  r.tried = true;
  // What a failed lock has to put back (the core's window is already the switch's to restore).
  const uint32_t foundMux = h.rd(kGcc + kGccUsb3PhyPipeMux), foundExtraInp = h.rd(kQscratch + kQscratchExtraInp);
  const auto unwind = [&]() {
    // Linux's usb_power_off, the pipe back to TCXO, UTMI-as-PIPE and SS_DISABLE - the plain UTMI loan's footing.
    qmpStore(h, kQmp + kPcs + kPcsSwReset, h.rd(kQmp + kPcs + kPcsSwReset) | 1u, r, true);
    qmpStore(h, kQmp + kPcs + kPcsStart, h.rd(kQmp + kPcs + kPcsStart) & ~(kPcsSerdesStart | kPcsStartBit), r, true);
    qmpStore(h, kQmp + kPcs + kPcsPowerDown, h.rd(kQmp + kPcs + kPcsPowerDown) & ~kSwPwrdn, r, true);
    qmpStore(h, kGcc + kGccUsb3PhyPipeMux, (foundMux & ~3u) | kPipeMuxTcxo, r, false);
    unsigned stores = 0, glueStores = 0;
    selectUtmiAsPipe(h, stores, glueStores);
    r.stores += stores;
    r.glueStores += glueStores;
    qmpStore(h, kQscratch + kQscratchExtraInp, (foundExtraInp & ~kQscratchSsDisable) | kQscratchSsDisable, r, false);
  };
  // c1: the power domain, the branches, the reference clock.
  const uint32_t gdsc = h.rd(kGcc + kGccUsb3PhyGdsc);
  if (!(gdsc & kGdscPwrOn)) {
    r.gdscWasOff = true;
    if (!qmpStore(h, kGcc + kGccUsb3PhyGdsc, (gdsc & ~(kGdscSwCollapse | kGdscWaitMask)) | kGdscWaits | kGdscRetainFf, r, false)) {
      r.why = "the clocks read off before the GDSC store";
      return r;
    }
    if (!waitBits(h, kGcc + kGccUsb3PhyGdsc, kGdscPwrOn, kGdscPwrOn, 10000, 100, nullptr)) {
      r.why = "the USB3 PHY GDSC does not power on within 10 ms";
      return r;
    }
  }
  const auto branch = [&](uint32_t off, bool &wasOff) {
    const uint32_t v = h.rd(kGcc + off);
    if (!(v & kCbcrClkOff)) return true;
    wasOff = true;
    return qmpStore(h, kGcc + off, v | kCbcrClkEnable, r, false) &&
           waitBits(h, kGcc + off, kCbcrClkOff, 0, 10000, 100, nullptr);
  };
  if (!branch(kGccUsb3PhyAux, r.auxWasOff) || !branch(kGccUsb3PhyComAux, r.comAuxWasOff)) {
    r.why = "a QMP branch clock does not come on";
    return r;
  }
  const uint32_t ref = h.rd(kTcsrUsb3ClkRef);
  if (!(ref & 1u)) {
    r.refWasOff = true;
    if (!qmpStore(h, kTcsrUsb3ClkRef, ref | 1u, r, false)) {
      r.why = "the clocks read off before the clkref store";
      return r;
    }
  }
  // Both block resets pulsed (assert, 20 us, deassert).
  const uint32_t bcr1 = h.rd(kGcc + kGccUsb3PhyPrimBcr), bcr2 = h.rd(kGcc + kGccUsb3DpPhyPrimBcr);
  if (!qmpStore(h, kGcc + kGccUsb3PhyPrimBcr, bcr1 | kBcrReset, r, false) ||
      !qmpStore(h, kGcc + kGccUsb3DpPhyPrimBcr, bcr2 | kBcrReset, r, false)) {
    r.why = "the clocks read off before a BCR store";
    return r;
  }
  h.delayUs(20);
  if (!qmpStore(h, kGcc + kGccUsb3PhyPrimBcr, bcr1 & ~kBcrReset, r, false) ||
      !qmpStore(h, kGcc + kGccUsb3DpPhyPrimBcr, bcr2 & ~kBcrReset, r, false)) {
    r.why = "the clocks read off before a BCR store";
    return r;
  }
  r.bcrPulsed = true;
  // com_init, USB3-only mode: power-down, both resets to software, the orientation port-select, the mode, the USB3 reset back
  // to hardware, SWI/SW_RESET clear, the PCS powered down (the v8 layout has no AON toggle; sm8750 inverts no CC polarity).
  const uint32_t typec = kTypecPortSelectMux | (flipped ? kTypecPortSelectVal : 0);
  r.typec = typec;
  r.phyMode = kPhyModeUsb3;
  bool comOk = qmpStore(h, kQmp + kDpComPowerDown, h.rd(kQmp + kDpComPowerDown) | kSwPwrdn, r, true) &&
               qmpStore(h, kQmp + kDpComResetOvrd,
                        h.rd(kQmp + kDpComResetOvrd) | (kSwDpPhyResetMux | kSwDpPhyReset | kSwUsb3PhyResetMux | kSwUsb3PhyReset), r, true) &&
               qmpStore(h, kQmp + kDpComTypec, typec, r, true) &&
               qmpStore(h, kQmp + kDpComPhyMode, kPhyModeUsb3, r, true) &&
               qmpStore(h, kQmp + kDpComResetOvrd, h.rd(kQmp + kDpComResetOvrd) & ~(kSwUsb3PhyResetMux | kSwUsb3PhyReset), r, true) &&
               qmpStore(h, kQmp + kDpComSwi, h.rd(kQmp + kDpComSwi) & ~3u, r, true) &&
               qmpStore(h, kQmp + kDpComSwReset, h.rd(kQmp + kDpComSwReset) & ~1u, r, true) &&
               qmpStore(h, kQmp + kPcs + kPcsPowerDown, h.rd(kQmp + kPcs + kPcsPowerDown) | kSwPwrdn, r, true);
  if (!comOk) {
    r.why = "the clocks read off during the DP_COM sequence: nothing more written";
    return r;
  }
  // The word lists (the sm8750 USB3 tables), then start and the ready poll.
  if (!detail::writeTable(h, kQmp + kUsb3Serdes, kQmpUsb3Serdes, kQmpUsb3SerdesCount, r) ||
      !detail::writeLaneTable(h, kQmp + kUsb3Txa, kQmp + kUsb3Txb, kQmpUsb3Tx, kQmpUsb3TxCount, r) ||
      !detail::writeLaneTable(h, kQmp + kUsb3Rxa, kQmp + kUsb3Rxb, kQmpUsb3Rx, kQmpUsb3RxCount, r) ||
      !detail::writeTable(h, kQmp + kPcs, kQmpUsb3Pcs, kQmpUsb3PcsCount, r) ||
      !detail::writeTable(h, kQmp + kUsb3PcsUsb, kQmpUsb3PcsUsb, kQmpUsb3PcsUsbCount, r)) {
    r.why = "the clocks read off inside a word list: nothing more written";
    return r;
  }
  if (!qmpStore(h, kQmp + kPcs + kPcsSwReset, h.rd(kQmp + kPcs + kPcsSwReset) & ~1u, r, true) ||
      !qmpStore(h, kQmp + kPcs + kPcsStart, h.rd(kQmp + kPcs + kPcsStart) | kPcsSerdesStart | kPcsStartBit, r, true)) {
    r.why = "the clocks read off before the PCS start";
    return r;
  }
  r.pcsStatus1 = h.rd(kQmp + kPcs + kPcsStatus1);
  if (!waitBits(h, kQmp + kPcs + kPcsStatus1, kPcsPhyStatus, 0, kQmpLockTimeoutUs, kQmpLockStepUs, &r.lockUs)) {
    r.pcsStatus1 = h.rd(kQmp + kPcs + kPcsStatus1);
    r.why = "PCS_STATUS1.PHYSTATUS stays set: the PHY did not lock";
    unwind();
    r.fallback = true;
    r.tried = false;   // unwound: nothing left for qmpDown
    return r;
  }
  // The real PIPE: the mux to the PHY's pipe, its branch on, the UTMI selects off, SS_DISABLE clear (apply_usb_mode(!utmi)).
  const uint32_t mux = h.rd(kGcc + kGccUsb3PhyPipeMux), pipe = h.rd(kGcc + kGccUsb3PhyPipe);
  if (!qmpStore(h, kGcc + kGccUsb3PhyPipeMux, (mux & ~3u) | kPipeMuxPhy, r, false)) {
    r.why = "the clocks read off before the pipe mux store";
    return r;
  }
  if (pipe & kCbcrClkOff) {
    if (!qmpStore(h, kGcc + kGccUsb3PhyPipe, pipe | kCbcrClkEnable, r, false)) {
      r.why = "the clocks read off before the pipe branch store";
      return r;
    }
  }
  unsigned stores = 0, glueStores = 0;
  if (!selectRealPipe(h, stores, glueStores)) {
    r.why = "the clocks read off before a QSCRATCH store: the real PIPE not selected";
    return r;
  }
  r.stores += stores;
  r.glueStores += glueStores;
  if (!qmpStore(h, kQscratch + kQscratchExtraInp, h.rd(kQscratch + kQscratchExtraInp) & ~kQscratchSsDisable, r, false)) {
    r.why = "the clocks read off before the EXTRA_INP store";
    return r;
  }
  r.pipeMux = h.rd(kGcc + kGccUsb3PhyPipeMux) & 3u;
  r.pipeBranch = h.rd(kGcc + kGccUsb3PhyPipe);
  r.extraInp = h.rd(kQscratch + kQscratchExtraInp);
  r.qsGeneral = h.rd(kQscratch + kQsGeneralCfg);
  if (r.pipeMux != kPipeMuxPhy || (r.extraInp & kQscratchSsDisable)) {
    r.why = "the pipe mux or EXTRA_INP did not read back";
    return r;
  }
  r.ok = true;
  return r;
}

// The session's end, before backToDevice (the xHCI already stopped): the PCS off, the pipe back to TCXO, UTMI-as-PIPE and
// SS_DISABLE restored. False: the clocks read off somewhere - the caller holds the controller for its boot guard.
template <class Hal> QmpDownResult qmpDown(Hal &h)
{
  using namespace pianohw;
  using pianohw::kGcc;
  QmpDownResult r;
  if (!h.glueClocked()) {
    r.why = "the core is not powered/clocked: nothing written";
    return r;
  }
  const auto put = [&](uint64_t pa, uint32_t v, bool phyWindow) {
    if (!h.glueClocked() || (phyWindow && !qmpClocked(h))) return false;
    h.wr(pa, v);
    ++r.stores;
    return true;
  };
  if (!put(kQmp + kPcs + kPcsSwReset, h.rd(kQmp + kPcs + kPcsSwReset) | 1u, true) ||
      !put(kQmp + kPcs + kPcsStart, h.rd(kQmp + kPcs + kPcsStart) & ~(kPcsSerdesStart | kPcsStartBit), true) ||
      !put(kQmp + kPcs + kPcsPowerDown, h.rd(kQmp + kPcs + kPcsPowerDown) & ~kSwPwrdn, true)) {
    r.why = "the clocks read off during the PCS power-down";
    return r;
  }
  if (!put(kGcc + kGccUsb3PhyPipeMux, (h.rd(kGcc + kGccUsb3PhyPipeMux) & ~3u) | kPipeMuxTcxo, false)) {
    r.why = "the clocks read off before the pipe mux store";
    return r;
  }
  unsigned stores = 0, glueStores = 0;
  if (!selectUtmiAsPipe(h, stores, glueStores)) {
    r.why = "the clocks read off before a QSCRATCH store: UTMI-as-PIPE not restored";
    return r;
  }
  r.stores += stores;
  r.glueStores += glueStores;
  if (!put(kQscratch + kQscratchExtraInp, h.rd(kQscratch + kQscratchExtraInp) | kQscratchSsDisable, false)) {
    r.why = "the clocks read off before the EXTRA_INP store";
    return r;
  }
  r.pipeMux = h.rd(kGcc + kGccUsb3PhyPipeMux) & 3u;
  r.extraInp = h.rd(kQscratch + kQscratchExtraInp);
  r.qsGeneral = h.rd(kQscratch + kQsGeneralCfg);
  r.pcsStart = h.rd(kQmp + kPcs + kPcsStart);
  r.pcsPowerDown = h.rd(kQmp + kPcs + kPcsPowerDown);
  r.ok = r.pipeMux == kPipeMuxTcxo && (r.extraInp & kQscratchSsDisable) && utmiAsPipeBits(r.qsGeneral) &&
         !(r.pcsStart & (kPcsSerdesStart | kPcsStartBit)) && !(r.pcsPowerDown & kSwPwrdn);
  if (!r.ok) r.why = "the teardown did not read back";
  return r;
}

}  // namespace pianousbhost
