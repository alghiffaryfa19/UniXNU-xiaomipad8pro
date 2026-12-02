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
//         EXTRA_INP_REG (0x1e4) bit 5 SS_DISABLE cleared. A PHYSTATUS timeout unwinds everything (below), the recovery verified
//         on the registers, and only a verified unwind lets the loan go on on UTMI: the fallback is the plain high-speed loan,
//         never a dead SuperSpeed port, and an unwind that does not verify keeps the caller's qmpDown owed (the session aborts).
//   down: PCS power-off (SW_RESET set, start bits clear, POWER_DOWN clear - Linux's usb_power_off), the pipe mux back to TCXO (2),
//         the UTMI-as-PIPE selects restored (XhciHost.h's selectUtmiAsPipe, each store behind the gate) and SS_DISABLE set - the
//         core on the same USB2-only footing PianoDwc3's takeover expects, before backToDevice restores the overrides.
// The clock rule is XhciHost.h's, extended to the new writes and to every read of the sequence: a GCC/QSCRATCH access only right
// after glueClocked() read true, a PHY-window access only after the glue and the PHY's own power/clock gate (GDSC + aux +
// com_aux) re-read on - stores and reads alike, and every poll iteration re-gates. A clock that drops mid-bring-up stops the
// sequence before the access, exactly like a glue store (the K:7dffd78b342d pattern).
#pragma once
#include <stdint.h>
#include "XhciHost.h"
#include "../include/PianoUsbComboLease.h"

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

// One MMIO read behind the same gate as a store (every read of the QMP sequence is gated too: a read with the clocks dropped
// would latch stale bus zeroes - or stall the bus - exactly like a store). False: nothing was read, *v untouched.
template <class Hal> bool qmpGatedRead(Hal &h, uint64_t pa, uint32_t &v, bool phyWindow)
{
  if (!h.glueClocked()) return false;
  if (phyWindow && !qmpClocked(h)) return false;
  v = h.rd(pa);
  return true;
}

namespace detail {
// The polls' outcome: matched, its bound honestly elapsed (a genuine timeout: the caller unwinds), or the clocks dropped
// (nothing further is read or written: the caller reports the clock loss and holds).
enum class Poll { matched, timedOut, clockLost };
// The poll, every iteration behind the gates: the glue gate - and, in the PHY window, the PHY's own power/clock gate -
// re-read before the register, each iteration (a clock that drops mid-poll stops the poll at once, before the next read).
template <class Hal> Poll gatedPoll(Hal &h, uint64_t pa, uint32_t mask, uint32_t want, uint32_t timeoutUs, uint32_t stepUs,
                                    uint32_t *waited, bool phyWindow)
{
  uint32_t t = 0;
  for (;;) {
    if (!h.glueClocked() || (phyWindow && !qmpClocked(h))) {
      if (waited) *waited = t;
      return Poll::clockLost;
    }
    if ((h.rd(pa) & mask) == want) {
      if (waited) *waited = t;
      return Poll::matched;
    }
    if (t >= timeoutUs) {
      if (waited) *waited = t;
      return Poll::timedOut;
    }
    if (stepUs >= 1000) h.sleepMs(stepUs / 1000);
    else h.delayUs(stepUs);
    t += stepUs;
  }
}
}  // namespace detail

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
// the UTMI clock forced off, the two selects cleared, the UTMI clock back on, 100 us each step, every read and store behind the gate.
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
  uint32_t v = 0;
  if (!qmpGatedRead(h, cfg, v, false) || !put(v | kQsPipeUtmiClkDis, glueStores)) return false;
  h.delayUs(100);
  v = 0;
  if (!qmpGatedRead(h, cfg, v, false) || !put(v & ~(kQsPipeUtmiClkSel | kQsPipe3PhystatusSw), glueStores)) return false;
  h.delayUs(100);
  v = 0;
  if (!qmpGatedRead(h, cfg, v, false)) return false;
  return put(v & ~kQsPipeUtmiClkDis, glueStores);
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
  // What a failed lock has to put back (the core's window is already the switch's to restore). The reads are gated like the
  // stores: a clock that dropped between the entry check and here reads nothing.
  uint32_t foundMux = 0, foundExtraInp = 0;
  if (!qmpGatedRead(h, kGcc + kGccUsb3PhyPipeMux, foundMux, false) ||
      !qmpGatedRead(h, kQscratch + kQscratchExtraInp, foundExtraInp, false)) {
    r.why = "the clocks read off before the found-word reads";
    return r;
  }
  // A read-modify-write with the read behind the same gates as the store: no read, no transform, no store.
  const auto modify = [&](uint64_t pa, auto f, bool phyWindow) {
    uint32_t v = 0;
    return qmpGatedRead(h, pa, v, phyWindow) && qmpStore(h, pa, f(v), r, phyWindow);
  };
  // Linux's usb_power_off, the pipe back to TCXO, UTMI-as-PIPE and SS_DISABLE - the plain UTMI loan's footing. Every step is
  // checked (each attempted even when an earlier one was refused) and the recovery is verified on the registers: only then is
  // the UTMI fallback declared and tried cleared; an unverified unwind leaves tried set (the caller owes qmpDown and holds).
  const auto unwind = [&]() {
    uint32_t v = 0;
    const bool s1 = qmpGatedRead(h, kQmp + kPcs + kPcsSwReset, v, true) &&
                    qmpStore(h, kQmp + kPcs + kPcsSwReset, v | 1u, r, true);
    v = 0;
    const bool s2 = qmpGatedRead(h, kQmp + kPcs + kPcsStart, v, true) &&
                    qmpStore(h, kQmp + kPcs + kPcsStart, v & ~(kPcsSerdesStart | kPcsStartBit), r, true);
    v = 0;
    const bool s3 = qmpGatedRead(h, kQmp + kPcs + kPcsPowerDown, v, true) &&
                    qmpStore(h, kQmp + kPcs + kPcsPowerDown, v & ~kSwPwrdn, r, true);
    const bool s4 = qmpStore(h, kGcc + kGccUsb3PhyPipeMux, (foundMux & ~3u) | kPipeMuxTcxo, r, false);
    unsigned stores = 0, glueStores = 0;
    const bool s5 = selectUtmiAsPipe(h, stores, glueStores);
    r.stores += stores;
    r.glueStores += glueStores;
    v = 0;
    const bool s6 = qmpGatedRead(h, kQscratch + kQscratchExtraInp, v, false) &&
                    qmpStore(h, kQscratch + kQscratchExtraInp, foundExtraInp | kQscratchSsDisable, r, false);
    uint32_t mux = 0, general = 0, extra = 0, start = 0;
    const bool readBack = qmpGatedRead(h, kGcc + kGccUsb3PhyPipeMux, mux, false) &&
                          qmpGatedRead(h, kQscratch + kQsGeneralCfg, general, false) &&
                          qmpGatedRead(h, kQscratch + kQscratchExtraInp, extra, false) &&
                          qmpGatedRead(h, kQmp + kPcs + kPcsStart, start, true);
    return s1 && s2 && s3 && s4 && s5 && s6 && readBack && (mux & 3u) == kPipeMuxTcxo && utmiAsPipeBits(general) &&
           (extra & kQscratchSsDisable) && !(start & (kPcsSerdesStart | kPcsStartBit));
  };
  // c1: the power domain, the branches, the reference clock.
  uint32_t gdsc = 0;
  if (!qmpGatedRead(h, kGcc + kGccUsb3PhyGdsc, gdsc, false)) {
    r.why = "the clocks read off before the GDSC read";
    return r;
  }
  if (!(gdsc & kGdscPwrOn)) {
    r.gdscWasOff = true;
    if (!qmpStore(h, kGcc + kGccUsb3PhyGdsc, (gdsc & ~(kGdscSwCollapse | kGdscWaitMask)) | kGdscWaits | kGdscRetainFf, r, false)) {
      r.why = "the clocks read off before the GDSC store";
      return r;
    }
    const detail::Poll p = detail::gatedPoll(h, kGcc + kGccUsb3PhyGdsc, kGdscPwrOn, kGdscPwrOn, 10000, 100, nullptr, false);
    if (p != detail::Poll::matched) {
      r.why = p == detail::Poll::clockLost ? "the clocks read off during the GDSC wait" : "the USB3 PHY GDSC does not power on within 10 ms";
      return r;
    }
  }
  const auto branch = [&](uint32_t off, bool &wasOff) {
    uint32_t v = 0;
    if (!qmpGatedRead(h, kGcc + off, v, false)) return false;
    if (!(v & kCbcrClkOff)) return true;
    wasOff = true;
    return qmpStore(h, kGcc + off, v | kCbcrClkEnable, r, false) &&
           detail::gatedPoll(h, kGcc + off, kCbcrClkOff, 0, 10000, 100, nullptr, false) == detail::Poll::matched;
  };
  if (!branch(kGccUsb3PhyAux, r.auxWasOff) || !branch(kGccUsb3PhyComAux, r.comAuxWasOff)) {
    r.why = "a QMP branch clock does not come on";
    return r;
  }
  uint32_t ref = 0;
  if (!qmpGatedRead(h, kTcsrUsb3ClkRef, ref, false)) {
    r.why = "the clocks read off before the clkref read";
    return r;
  }
  if (!(ref & 1u)) {
    r.refWasOff = true;
    if (!qmpStore(h, kTcsrUsb3ClkRef, ref | 1u, r, false)) {
      r.why = "the clocks read off before the clkref store";
      return r;
    }
  }
  // Both block resets pulsed (assert, 20 us, deassert).
  uint32_t bcr1 = 0, bcr2 = 0;
  if (!qmpGatedRead(h, kGcc + kGccUsb3PhyPrimBcr, bcr1, false) || !qmpGatedRead(h, kGcc + kGccUsb3DpPhyPrimBcr, bcr2, false)) {
    r.why = "the clocks read off before a BCR read";
    return r;
  }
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
  bool comOk = modify(kQmp + kDpComPowerDown, [](uint32_t v) { return v | kSwPwrdn; }, true) &&
               modify(kQmp + kDpComResetOvrd,
                      [](uint32_t v) { return v | (kSwDpPhyResetMux | kSwDpPhyReset | kSwUsb3PhyResetMux | kSwUsb3PhyReset); }, true) &&
               qmpStore(h, kQmp + kDpComTypec, typec, r, true) &&
               qmpStore(h, kQmp + kDpComPhyMode, kPhyModeUsb3, r, true) &&
               modify(kQmp + kDpComResetOvrd, [](uint32_t v) { return v & ~(kSwUsb3PhyResetMux | kSwUsb3PhyReset); }, true) &&
               modify(kQmp + kDpComSwi, [](uint32_t v) { return v & ~3u; }, true) &&
               modify(kQmp + kDpComSwReset, [](uint32_t v) { return v & ~1u; }, true) &&
               modify(kQmp + kPcs + kPcsPowerDown, [](uint32_t v) { return v | kSwPwrdn; }, true);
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
  if (!modify(kQmp + kPcs + kPcsSwReset, [](uint32_t v) { return v & ~1u; }, true) ||
      !modify(kQmp + kPcs + kPcsStart, [](uint32_t v) { return v | kPcsSerdesStart | kPcsStartBit; }, true)) {
    r.why = "the clocks read off before the PCS start";
    return r;
  }
  if (!qmpGatedRead(h, kQmp + kPcs + kPcsStatus1, r.pcsStatus1, true)) {
    r.why = "the clocks read off before the PHYSTATUS read";
    return r;
  }
  const detail::Poll poll = detail::gatedPoll(h, kQmp + kPcs + kPcsStatus1, kPcsPhyStatus, 0, kQmpLockTimeoutUs, kQmpLockStepUs, &r.lockUs, true);
  if (poll == detail::Poll::clockLost) {
    r.why = "the clocks read off during the PHYSTATUS poll: nothing further read or written";
    return r;
  }
  if (poll == detail::Poll::timedOut) {
    if (!qmpGatedRead(h, kQmp + kPcs + kPcsStatus1, r.pcsStatus1, true)) {
      r.why = "the clocks read off before the PHYSTATUS read-back";
      return r;
    }
    r.why = "PCS_STATUS1.PHYSTATUS stays set: the PHY did not lock";
    if (!unwind()) return r;   // the recovery did not verify: tried stays, the caller owes qmpDown and holds
    r.fallback = true;
    r.tried = false;   // verified unwound: the core reads back on the UTMI loan's footing, nothing left for qmpDown
    return r;
  }
  // The real PIPE: the mux to the PHY's pipe, its branch on, the UTMI selects off, SS_DISABLE clear (apply_usb_mode(!utmi)).
  uint32_t mux = 0, pipe = 0;
  if (!qmpGatedRead(h, kGcc + kGccUsb3PhyPipeMux, mux, false) || !qmpGatedRead(h, kGcc + kGccUsb3PhyPipe, pipe, false)) {
    r.why = "the clocks read off before the pipe-clock reads";
    return r;
  }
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
  if (!modify(kQscratch + kQscratchExtraInp, [](uint32_t v) { return v & ~kQscratchSsDisable; }, false)) {
    r.why = "the clocks read off before the EXTRA_INP store";
    return r;
  }
  if (!qmpGatedRead(h, kGcc + kGccUsb3PhyPipeMux, r.pipeMux, false) ||
      !qmpGatedRead(h, kGcc + kGccUsb3PhyPipe, r.pipeBranch, false) ||
      !qmpGatedRead(h, kQscratch + kQscratchExtraInp, r.extraInp, false) ||
      !qmpGatedRead(h, kQscratch + kQsGeneralCfg, r.qsGeneral, false)) {
    r.why = "the clocks read off before the read-back";
    return r;
  }
  r.pipeMux &= 3u;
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
  // A read-modify-write with the read behind the same gates as the store: no read, no transform, no store.
  const auto modify = [&](uint64_t pa, auto f, bool phyWindow) {
    uint32_t v = 0;
    return qmpGatedRead(h, pa, v, phyWindow) && put(pa, f(v), phyWindow);
  };
  if (!modify(kQmp + kPcs + kPcsSwReset, [](uint32_t v) { return v | 1u; }, true) ||
      !modify(kQmp + kPcs + kPcsStart, [](uint32_t v) { return v & ~(kPcsSerdesStart | kPcsStartBit); }, true) ||
      !modify(kQmp + kPcs + kPcsPowerDown, [](uint32_t v) { return v & ~kSwPwrdn; }, true)) {
    r.why = "the clocks read off during the PCS power-down";
    return r;
  }
  if (!modify(kGcc + kGccUsb3PhyPipeMux, [](uint32_t v) { return (v & ~3u) | kPipeMuxTcxo; }, false)) {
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
  if (!modify(kQscratch + kQscratchExtraInp, [](uint32_t v) { return v | kQscratchSsDisable; }, false)) {
    r.why = "the clocks read off before the EXTRA_INP store";
    return r;
  }
  if (!qmpGatedRead(h, kGcc + kGccUsb3PhyPipeMux, r.pipeMux, false) ||
      !qmpGatedRead(h, kQscratch + kQscratchExtraInp, r.extraInp, false) ||
      !qmpGatedRead(h, kQscratch + kQsGeneralCfg, r.qsGeneral, false) ||
      !qmpGatedRead(h, kQmp + kPcs + kPcsStart, r.pcsStart, true) ||
      !qmpGatedRead(h, kQmp + kPcs + kPcsPowerDown, r.pcsPowerDown, true)) {
    r.why = "the clocks read off before the read-back";
    return r;
  }
  r.pipeMux &= 3u;
  r.ok = r.pipeMux == kPipeMuxTcxo && (r.extraInp & kQscratchSsDisable) && utmiAsPipeBits(r.qsGeneral) &&
         !(r.pcsStart & (kPcsSerdesStart | kPcsStartBit)) && !(r.pcsPowerDown & kSwPwrdn);
  if (!r.ok) r.why = "the teardown did not read back";
  return r;
}

// ----------------------------------------------------------------------------------------------- the caller's safety gates
// The xHCI (our probe or Apple's driver) starts only on a locked PHY or a verified UTMI unwind: a refused bring-up left the
// switch's UTMI loan (a session may still abort cleanly), anything programmed-but-unconfirmed must not run a probe against a
// half-programmed PHY - the caller ends the session instead, and the owed qmpDown runs there.
inline bool qmpXhciAllowed(const QmpUpResult &up) { return up.ok || (up.fallback && !up.tried); }

// A DP claim beside a live USB3 route pins the lane for the whole DP lease (the DP2 dock, PianoUsbComboLease.h): the QMP
// power-down - and with it the device reclaim - waits until DP lets go.
inline bool qmpTeardownPinnedByDp(uint32_t word) { return (word & PianoUsbComboLease::kDp) && (word & PianoUsbComboLease::kUsb3Mask); }

// The end-of-session admission of the QMP power-down: the xHCI's stop must be confirmed first (a still-running controller is
// never powered down under), then a DP2 pin defers. holdStop and holdPin keep the controller held and forbid the reclaim.
enum class QmpDownAdmission { admit, holdStop, holdPin };
inline QmpDownAdmission qmpDownAdmission(bool stopped, uint32_t word)
{
  if (!stopped) return QmpDownAdmission::holdStop;
  if (qmpTeardownPinnedByDp(word)) return QmpDownAdmission::holdPin;
  return QmpDownAdmission::admit;
}

// The loan worker's claim bookkeeping (PianoUsbHost.cpp's port thread): exactly one claim is attempted per pass - the USB3
// route for a SuperSpeed loan, its orientation recorded the moment the claim lands (so every later release, after a failed
// begin or the session's end, names the claimed bit even when the loan never began) - never both claims in sequence (a held
// USB3 route answers the UTMI host's question without touching the word). A release the word refuses (a DP2 dock still pins
// the route) keeps the local claim: the next pass retries, nothing leaks.
struct QmpLoanLease {
  bool usb3 = false, usb2 = false;
  unsigned flipped = 0;   // the claimed USB3 route's orientation witness (1 normal, 2 reverse), recorded at claim time
  bool claimUsb3(PianoUsbComboLease &l, bool flip)
  {
    if (usb3) return true;
    flipped = flip ? 2 : 1;
    return usb3 = l.claimUsb3(flip);
  }
  bool claimUsb2Host(PianoUsbComboLease &l)
  {
    if (usb2 || usb3) return true;   // one claim per worker: a held route is never followed by a second claim
    return usb2 = l.claimUsb2Host();
  }
  bool releaseUsb3(PianoUsbComboLease &l)
  {
    if (!usb3) return true;
    if (!l.releaseUsb3(flipped == 2)) return false;   // the word refuses: the claim stays ours for the next pass
    usb3 = false;
    return true;
  }
  void releaseUsb2Host(PianoUsbComboLease &l)
  {
    if (!usb2) return;
    l.releaseUsb2Host();
    usb2 = false;
  }
};

}  // namespace pianousbhost
