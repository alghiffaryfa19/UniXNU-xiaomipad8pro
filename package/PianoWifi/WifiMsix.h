// SPDX-License-Identifier: BSD-2-Clause-Patent
// PianoWifi level 6/7, the endpoint's MSI wake (P0 K11 #3, 2026-12-01): the WCN7850's completions (the MHI event rings, the
// copy engine's rings, the data-path rings) reach the host as PCIe MSIs, and the associated ladder sleeps on them instead of
// polling the chip every 2 ms. Pure pieces here (the register facts, the word builders, the probe/miss/fallback state
// machine); the SPI line, the wake word and the ladder's sleep live in PianoWifi.cpp on PianoIrq.h.
//
// The route (facts, each read from a source named below):
//   the controller's integrated MSI receiver (DesignWare "iMSI-RX"): an inbound MWr whose address matches MSI_CTRL_ADDR is
//   terminated by the receiver and never reaches the AXI bus, so the target can be any 32-bit address no BAR uses. The
//   message's data value is the vector number: bits [4:0] index the status bit, bits above pick the group of 32. The
//   receiver's registers sit in the controller's DBI space and its eight groups raise the controller's "msi0".."msi7" lines
//   (GIC SPI 141..148; WifiHw.h: the DT's interrupts), "global" SPI 140 beside them.
//     reference: torvalds/linux drivers/pci/controller/dwc/pcie-designware.h (PCIE_MSI_ADDR_LO 0x820, ADDR_HI 0x824,
//     INTR0_ENABLE 0x828, INTR0_MASK 0x82c, INTR0_STATUS 0x830, MAX_MSI_IRQS 256, 32 per ctrl, 12-byte ctrl stride;
//     pcie-designware-host.c: msg->data = hwirq, dw_handle_msi_irq reads INTR0_STATUS, dw_pci_bottom_ack clears it
//     write-one-to-clear; the MSI target "doesn't need to be mapped ... terminated by the iMSI-RX ... try cfg0_base",
//     per DWC databook r6.21a §3.10.2.3).
//   the target address: kConfig (0x40100000), the controller's config-window base — the same 32-bit address Linux's DWC
//   host picks first (pp->cfg0_base), and on this board a plain PCIe memory address.
//   the endpoint: its MSI capability (WifiPbl.h msiEnable) is programmed with the receiver's address and a data base of 0,
//   with 32 vectors enabled (MME 5): the firmware's per-vector data is then the cap's data base plus the vector number,
//   which is what MHI's contexts already carry — WifiMhi.h's BHI_INTVEC 0 and the two event rings' vectors 1 and 2.
//   the chip's rings: each ring of the copy engine and the data path carries its own MSI1 address/data (both directions at
//   the same block-relative offsets) and its interrupt mitigation words. Verified on the WCN7850's register map
//   (ath12k wifi7/hal_wcn7850.c `wcn7850_regs`: SRC tcl1 base 0x900 with consumer_int_setup_ix0 0x930, ix1 0x934,
//   msi1_base 0x948/0x94c/0x950; DST reo1 base 0x4e4 with producer_int_setup 0x508, msi1_base 0x52c/0x530/0x534 — deltas
//   0x30/0x34/0x48/0x4c/0x50 from either block; field masks wifi7/hal.h: timer threshold bits 31:16, batch counter 14:0,
//   low threshold 15:0, MSI1 address high bits 7:0, MSI1 enable bit 8; the DST ring's timer threshold goes in as microseconds
//   divided by eight, the SRC ring's as microseconds). ath12k's mitigation for the users: transmit 1000 us / 256 entries,
//   receive 200 us / 128, everything else 256 us / 1 — the batch counter counts ring words (entries * entry words).
//   the vectors of this driver (INTR0 bits, one shared line): 0 BHI, 1 the MHI control event ring, 2 the MHI data event
//   ring (both WifiMhi.h's), 3 every copy-engine ring, 4 the shared data-path vector. With piano-wifi-msi-rings=1,
//   bits 5..9 identify the rings and bit 4 becomes unassigned so residual traffic on it is visible.
//   ath12k's own WCN7850 "one MSI" summary
//   (pci.c msi_config_one_msi: MHI, CE, WAKE and DP all on base vector 0) needs per-user vectors only to spread its NAPI
//   groups; this driver's whole data path already runs on the ladder's one thread, so the receiver's status word is read,
//   cleared and turned into one wake.
//   the hardware gate, honestly: Linux on piano delivers these MSIs through the GIC ITS (DT msi-map), which XNU does not
//   drive; this path uses the controller's own receiver and its msi0 SPI line instead, the route sheng (SM8550) takes.
//   Whether the SM8750's receiver is wired to its line is not verifiable from the host, so the bring-up probes it with a
//   bounded window and every miss ends in the polled fallback — the ladder keeps its own turn and nothing wedges.
#pragma once
#include <stdint.h>
#include "WifiHw.h"
#include "../common/PianoIrq.h"

namespace pianowifi {

// ---- the receiver's registers, in the controller's DBI window (kWinDbi) ----
constexpr uint32_t kMsiRxCtrlStride = 12;                       // INTRn block = INTR0 block + n * 12 bytes
constexpr uint32_t kMsiRxAddrLo = 0x820, kMsiRxAddrHi = 0x824;
constexpr uint32_t kMsiRxIntrEnable(unsigned ctrl) { return 0x828 + ctrl * kMsiRxCtrlStride; }
constexpr uint32_t kMsiRxIntrMask(unsigned ctrl) { return 0x82c + ctrl * kMsiRxCtrlStride; }
constexpr uint32_t kMsiRxIntrStatus(unsigned ctrl) { return 0x830 + ctrl * kMsiRxCtrlStride; }
// The target the endpoint's and the rings' MSI addresses name: the config-window base (kConfig, WifiHw.h), 32-bit.
constexpr uint64_t kMsixTargetAddr = kConfig;
constexpr uint32_t kMsixCtrlCount = 1;    // every vector of this driver lands in group 0 (msi0, SPI 141)
constexpr uint32_t kMsixMsiVectorCount = 32;
constexpr uint32_t kMsixRxEnableWord = 0xffffffffu;   // the endpoint's 32 allocated MSI vectors fill group 0
// The controller's own MSI lines (WifiHw.h: the DT's interrupts): "msi0".."msi7" are GIC SPI 141..148, "global" SPI 140.
constexpr uint32_t kSpiPcie0Msi0 = 141;

// The message's data value is the vector number: group = data / 32, status bit = data % 32.
constexpr uint32_t kMsixVecCtrl(unsigned data) { return data / 32u; }
constexpr uint32_t kMsixVecBit(unsigned data) { return data % 32u; }
constexpr uint32_t kMsixVecData(unsigned bit) { return bit; }   // this driver's vectors are all inside group 0

// This driver's vectors (INTR0 bits): WifiMhi.h owns 0..2 and CE uses 3.
constexpr uint32_t kMsixVecBhi = 0, kMsixVecMhiCtrl = 1, kMsixVecMhiData = 2, kMsixVecCe = 3, kMsixVecDp = 4;
constexpr uint32_t kMsixNonDpBits = (1u << kMsixVecBhi) | (1u << kMsixVecMhiCtrl) | (1u << kMsixVecMhiData) |
                                    (1u << kMsixVecCe);
enum class DpMsiRing : unsigned { tcl, txComp, reo, reoExc, rel3, count };
constexpr unsigned kDpMsiRingCount = unsigned(DpMsiRing::count);
constexpr unsigned kMsixVecDpRingFirst = kMsixVecDp + 1;
constexpr unsigned kMsixSplitDpEntries = kMsixVecDpRingFirst + kDpMsiRingCount;
constexpr uint32_t kMsixSharedDpBit = 1u << kMsixVecDp;
constexpr uint32_t kMsixSplitDpBits = ((1u << kDpMsiRingCount) - 1) << kMsixVecDpRingFirst;
constexpr uint32_t msixDpVector(DpMsiRing ring, bool split) { return split ? kMsixVecDpRingFirst + unsigned(ring) : kMsixVecDp; }

// ---- the endpoint's MSI-X capability (PCI cap 0x11), decoded; its table as this driver programs it ----
// The endpoint's table entries name the receiver's address with data = the entry's index. With the table programmed,
// MSI-X is enabled and legacy MSI is disabled. The config-space and BAR0 accesses live in PianoWifi.cpp
// (msixMissionRoute). Host tests: tests/msix_host.cpp.
constexpr uint32_t kMsixEntryBytes = 16;      // four dwords: addr low, addr high, data, vector control
constexpr uint32_t kMsixTableMaxEntries = 16; // bounds the writes and covers both DP layouts
static_assert(kMsixSplitDpEntries <= kMsixTableMaxEntries && kMsixSplitDpEntries <= kMsixMsiVectorCount);
struct MsixCapInfo {
  bool present = false;
  bool enabled = false, funcMask = false;
  uint32_t tableSize = 0;   // entries, from the control's 10:0 (which is the size - 1); 1..2048 per spec
  uint32_t tableBir = 0, tableOffset = 0, pbaBir = 0, pbaOffset = 0;
};
inline MsixCapInfo msixCapInfo(uint16_t ctrl, uint32_t tableDword, uint32_t pbaDword)
{
  MsixCapInfo i;
  i.present = true;
  i.enabled = (ctrl & kMsixCtlEnable) != 0;
  i.funcMask = (ctrl & kMsixCtlFuncMask) != 0;
  i.tableSize = (ctrl & 0x7ffu) + 1;
  i.tableBir = tableDword & 7u;
  i.tableOffset = tableDword & ~7u;
  i.pbaBir = pbaDword & 7u;
  i.pbaOffset = pbaDword & ~7u;
  return i;
}
// The table sits where this driver can write it: BAR0 (BIR 0), the offset 8-byte aligned, and every entry inside the mapped
// BAR — `offset + entries * 16` without overflowing, so a wild table word can never send a write out of the window.
inline bool msixTableInBar0(const MsixCapInfo &i, uint32_t entries, uint64_t barBytes)
{
  if (!i.present || !entries || i.tableBir || (i.tableOffset & 7u)) return false;
  const uint64_t span = uint64_t(entries) * kMsixEntryBytes;
  return i.tableOffset <= barBytes && span <= barBytes - i.tableOffset;
}
// How many entries this driver programs: the table's own size, bounded (a table smaller than the five vectors is taken as it
// is — the probe's miss machine stays the judge of the route).
inline uint32_t msixProgramCount(uint32_t tableSize)
{
  return tableSize < kMsixTableMaxEntries ? tableSize : kMsixTableMaxEntries;
}
// One entry's four words: the receiver's target address (kConfig, 32-bit: high 0), data = the vector index, entry unmasked.
struct MsixEntryWords { uint32_t addrLo = 0, addrHi = 0, data = 0, ctrl = 0; };
inline MsixEntryWords msixEntryWords(uint64_t targetAddr, uint32_t vector)
{
  MsixEntryWords w;
  w.addrLo = uint32_t(targetAddr & 0xffffffffu);
  w.addrHi = uint32_t(targetAddr >> 32);
  w.data = vector;
  w.ctrl = 0;
  return w;
}
// The route programmed in Linux's order and read back, as one pure piece. The table is quiesced first: with MSI-X
// enabled (a firmware that left it on), the function mask is set and its read back confirmed before any entry word
// moves — the endpoint never sees a half written entry — and that mask is cleared only by the final enable word after
// every entry verified (with MSI-X off nothing can be delivered, and the mask write is skipped). Then the entries,
// each one's address low AND high, data and vector control read back (a failed zero on the high word would route the
// messages to a wrong 64-bit address); a failure here leaves the enables as the quiesce left them. Then legacy MSI's
// enable off, read back and confirmed (per PCIe the two are mutually exclusive) before MSI-X is enabled at all; then
// MSI-X on with the function mask clear, both enables re-checked. The caller gives the config-space accessors (dword
// offsets), the BAR0 accessors (byte offsets, BOUNDED DIRECT reads and writes of the mapped BAR0 — never the windowed
// chipRead/chipWrite, whose remap at or above 0x80000 would land a table write on an unrelated register), the
// capability offsets, the message control as it reads now, the decoded capability, the target address and the mapped
// BAR0's size. Returns 0, or why it gave up — the caller then puts the level-4 route back (msixRestoreRoute: MSI-X off
// and confirmed, MSI re-armed) and lets the probe and its miss machine judge.
template <class CfgRd, class CfgWr, class BarRd, class BarWr>
inline const char *msixProgramRoute(uint32_t msiCap, uint32_t msixCap, uint16_t mxCtl, const MsixCapInfo &mx,
                                    uint64_t targetAddr, uint32_t barBytes, CfgRd cfgRd, CfgWr cfgWr, BarRd barRd, BarWr barWr,
                                    bool splitDp = false)
{
  const uint32_t entries = msixProgramCount(mx.tableSize);
  if (splitDp && entries < kMsixSplitDpEntries) return "the MSI-X table has too few entries for per-ring DP MSI";
  if (!msixTableInBar0(mx, entries, barBytes)) return "the table is not inside the mapped BAR0";
  // The two capabilities are still themselves before anything is written: a config space that moved is not one to program.
  if (msiCap && (cfgRd(msiCap) & 0xffu) != kCapIdMsi) return "the MSI capability is gone";
  if ((cfgRd(msixCap) & 0xffu) != kCapIdMsix) return "the MSI-X capability is gone";
  // The quiesce: the function mask covers every entry at once, and its read back is confirmed before the first table
  // word is written.
  if (mx.enabled) {
    const uint32_t head = cfgRd(msixCap);
    cfgWr(msixCap, (head & 0xffffu) | ((uint32_t(uint16_t(head >> 16)) | kMsixCtlFuncMask) << 16));
    if (!(cfgRd(msixCap) >> 16 & kMsixCtlFuncMask)) return "the MSI-X function mask did not set";
  }
  for (uint32_t i = 0; i < entries; ++i) {
    const MsixEntryWords w = msixEntryWords(targetAddr, i);
    const uint32_t at = mx.tableOffset + i * kMsixEntryBytes;
    barWr(at + 0, w.addrLo);
    barWr(at + 4, w.addrHi);
    barWr(at + 8, w.data);
    barWr(at + 12, w.ctrl);
    if (barRd(at + 0) != w.addrLo || barRd(at + 4) != w.addrHi || barRd(at + 8) != w.data || barRd(at + 12) != w.ctrl)
      return "an MSI-X table entry did not read back";
  }
  if (msiCap) {
    const uint32_t head = cfgRd(msiCap);
    cfgWr(msiCap, (head & 0xffffu) | ((head & 0xffff0000u) & ~(kMsiCtlEnable << 16)));   // legacy MSI off
    if (cfgRd(msiCap) >> 16 & kMsiCtlEnable) return "the MSI enable did not clear";      // confirmed before MSI-X on
  }
  const uint32_t mxHead = cfgRd(msixCap);
  cfgWr(msixCap, (mxHead & 0xffffu) | (((uint32_t(mxCtl) & ~uint32_t(kMsixCtlFuncMask)) | kMsixCtlEnable) << 16));
  const uint32_t mxBack = cfgRd(msixCap);
  if (!(mxBack >> 16 & kMsixCtlEnable) || (mxBack >> 16 & kMsixCtlFuncMask)) return "the MSI-X control did not read back";
  if (msiCap && (cfgRd(msiCap) >> 16 & kMsiCtlEnable)) return "the MSI enable did not clear";
  return nullptr;
}
// The route put back after a failed program (the caller's restore): MSI-X's enable is written off and its read back
// CONFIRMED before the peer is touched — per PCIe the two enables are mutually exclusive, and re-arming legacy MSI
// beside an MSI-X enable that would not clear would leave both live at once. The caller's re-arm step (msiEnable on
// the receiver's address) runs only on a confirmed quiescence, and this returns what it returned; on a stuck MSI-X
// enable it returns false without calling it, and the caller logs why and leaves the endpoint quiescent — the ladder
// keeps its poll, the next boot tries the route again. The re-arm step owns the MSI capability's offset (msiEnable's).
template <class CfgRd, class CfgWr, class MsiOn>
inline bool msixRestoreRoute(uint32_t msixCap, CfgRd cfgRd, CfgWr cfgWr, MsiOn msiOn)
{
  const uint32_t head = cfgRd(msixCap);
  cfgWr(msixCap, (head & 0xffffu) | (((head >> 16) & ~uint32_t(kMsixCtlEnable)) << 16));
  if (cfgRd(msixCap) >> 16 & kMsixCtlEnable) return false;
  return bool(msiOn());
}

// ---- the words a ring gets when the MSI wake is asked for (block-relative offsets, both ring directions) ----
constexpr uint32_t kRingMsiBaseLo = 0x48, kRingMsiBaseHi = 0x4c, kRingMsiData = 0x50;
constexpr uint32_t kRingMsiBaseHiAddrShift = 32, kRingMsiBaseHiAddrMask = 0xffu, kRingMsiEnable = 1u << 8;
// source direction (the ring the host produces into): CONSUMER_INT_SETUP IX0 at kSrcRingConsumerInt0, IX1 at +4;
// destination direction: PRODUCER_INT_SETUP at kDstRingProducerInt.
constexpr uint32_t kRingIntTmrShift = 16, kRingIntTmrMask = 0xffffu;      // microseconds (producer setup: us / 8)
constexpr uint32_t kRingIntBatchShift = 0, kRingIntBatchMask = 0x7fffu;   // ring words (entries * descriptor words)
constexpr uint32_t kRingIntLowMask = 0xffffu;                           // IX1's low threshold in ring words
constexpr uint32_t kRingDstTmrDiv = 8;

// The mitigation of ath12k's users, as this driver's rings meet them (WifiHw.h holds the descriptors' word counts).
constexpr uint32_t kMsixTmrTxUs = 1000, kMsixBatchTxEntries = 256;    // the data-path transmit rings
constexpr uint32_t kMsixTmrRxUs = 200, kMsixBatchRxEntries = 128;     // the receive rings (the chip produces into)
constexpr uint32_t kMsixTmrOtherUs = 256, kMsixBatchOtherEntries = 1; // everything else

// The batch threshold is in descriptor words. The timer field takes whole microseconds in consumer setup and us/8
// in producer setup. A nonzero consumer IX1 enables the low-threshold interrupt.
struct MsixRingWords {
  uint32_t baseLo = 0, baseHi = 0, data = 0, intSetup = 0, intSetupLow = 0;
};
inline MsixRingWords msixRingWords(bool srcDirection, uint64_t targetAddr, uint32_t vecBit, uint32_t timerUs,
                                   uint32_t batchWords)
{
  MsixRingWords w;
  w.baseLo = uint32_t(targetAddr & 0xffffffffu);
  w.baseHi = uint32_t((targetAddr >> kRingMsiBaseHiAddrShift) & kRingMsiBaseHiAddrMask) | kRingMsiEnable;
  w.data = kMsixVecData(vecBit);
  const uint32_t tmr = (srcDirection ? timerUs : timerUs / kRingDstTmrDiv) & kRingIntTmrMask;
  w.intSetup = (tmr << kRingIntTmrShift) | (batchWords & kRingIntBatchMask);
  return w;
}
// Copy-engine moderation from ath12k ce.c. CE DST is host-produced, so its timer uses consumer IX0. The low threshold is
// specified in entries and written to IX1 in descriptor words, just as the HAL programs it.
enum class MsixCeRing { src, dst, status };
inline MsixRingWords msixRingFor(MsixCeRing ring, uint32_t entryWords, uint32_t entries)
{
  if (ring == MsixCeRing::dst) {
    MsixRingWords w = msixRingWords(true, kMsixTargetAddr, kMsixVecCe, 1024, 0);
    if (entries > 3) w.intSetupLow = ((entries - 3) * entryWords) & kRingIntLowMask;
    return w;
  }
  const bool src = ring == MsixCeRing::src;
  return msixRingWords(src, kMsixTargetAddr, kMsixVecCe, src ? 0 : 4096, entryWords);
}

// ---- the probe, the miss guard and the fallback: one state machine the ladder's turn reads ----
//   off        piano-wifi-msix=0: the polled ladder exactly as before.
//   probing    the line is attached and everything is programmed; the window (kMsixProbeWindowMs from begin) waits for the
//              first delivered interrupt (the bring-up itself makes completions); the ladder keeps its old poll meanwhile.
//   live       the ladder sleeps on the wake word, bounded by kMsixSliceMs; a slice that runs out while the rings moved
//              (work found, no interrupt delivered) is a miss; missLimit in a row falls back.
//   fallback   the polled ladder as before, with the line left attached but the wake no longer trusted (the strays' storm
//              guard at the distributor stays on duty). A new ladder pass starts a fresh probe if the line is usable.
// Two writers: the interrupt handler (delivered, stray) runs in primary interrupt context on the boot CPU; the ladder's
// thread runs the rest. The fields they share are volatile and stepped with the kernel's atomics, so both build the same
// on the host (where the tests call them in sequence).
struct Msix {
  enum Phase : uint8_t { off, probing, live, fallback };
  static constexpr uint32_t kMsixProbeWindowMs = 4000;
  static constexpr uint32_t kMsixSliceMs = 50;
  static constexpr uint32_t kMsixMissLimit = 8;

  volatile uint32_t phase = off;
  uint32_t missLimit = kMsixMissLimit;
  uint32_t probeFrom = 0;              // the ladder thread only, from begin() to the probe's end
  volatile uint32_t irqs = 0;          // delivered interrupts (the handler)
  volatile uint64_t dpIrqs = 0;        // DP-bearing deliveries since boot, written by the single SPI handler
  volatile uint64_t dpRingIrqs[kDpMsiRingCount] = {};
  volatile uint64_t unassignedIrqs = 0;  // deliveries with at least one unassigned group-0 bit
  volatile uint32_t unassignedBits = 0;  // union of those bits since boot
  volatile uint32_t dpBits = kMsixSharedDpBit;
  volatile uint32_t strays = 0;        // interrupts with no status or with unassigned vector bits (the handler)
  uint32_t timeouts = 0, misses = 0;   // the ladder thread only
  volatile uint32_t missRun = 0;       // the handler clears it, the ladder's timeouts raise it
  volatile uint32_t lastBits = 0;      // the last status word delivered (which vectors fired)
  const char *why = nullptr;           // a fallback's reason, or why it never probed (set before the phases it explains)

  Phase read() const { return Phase(__atomic_load_n(&phase, __ATOMIC_ACQUIRE)); }
  bool isProbing() const { return read() == probing; }
  bool isLive() const { return read() == live; }
  bool isPolled() const { return read() == off || read() == fallback; }
  void setPhase(Phase p) { __atomic_store_n(&phase, uint32_t(p), __ATOMIC_RELEASE); }
  bool probingExpired(uint32_t nowMs) const { return isProbing() && nowMs - probeFrom >= kMsixProbeWindowMs; }
  uint32_t irqCount() const { return __atomic_load_n(&irqs, __ATOMIC_ACQUIRE); }
  uint64_t dpIrqCount() const { return __atomic_load_n(&dpIrqs, __ATOMIC_ACQUIRE); }
  uint64_t dpRingIrqCount(DpMsiRing ring) const { return __atomic_load_n(&dpRingIrqs[unsigned(ring)], __ATOMIC_RELAXED); }
  uint32_t dpMask() const { return __atomic_load_n(&dpBits, __ATOMIC_ACQUIRE); }
  bool splitDp() const { return dpMask() == kMsixSplitDpBits; }
  void setSplitDp(bool split)
  {
    __atomic_store_n(&dpBits, split ? kMsixSplitDpBits : kMsixSharedDpBit, __ATOMIC_RELEASE);
  }

  void begin(bool requested, uint32_t nowMs)
  {
    if (!requested) {
      setPhase(off);
      why = "piano-wifi-msix=0";
      return;
    }
    probeFrom = nowMs;
    misses = timeouts = 0;
    __atomic_store_n(&missRun, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&irqs, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&strays, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&lastBits, 0u, __ATOMIC_RELAXED);
    why = nullptr;
    setPhase(probing);
  }

  // An interrupt arrived and its status word had bits (the handler). True when this ends the probe as live.
  bool delivered(uint32_t status, uint32_t dpMask = kMsixSharedDpBit)
  {
    uint32_t dpStatus = status & dpMask;
    if (dpStatus) {
      if (dpMask == kMsixSplitDpBits) {
        dpStatus >>= kMsixVecDpRingFirst;
        while (dpStatus) {
          const unsigned ring = unsigned(__builtin_ctz(dpStatus));
          __atomic_add_fetch(&dpRingIrqs[ring], 1, __ATOMIC_RELAXED);
          dpStatus &= dpStatus - 1;
        }
      }
      __atomic_add_fetch(&dpIrqs, 1, __ATOMIC_RELEASE);
    }
    __atomic_store_n(&lastBits, status, __ATOMIC_RELAXED);
    __atomic_add_fetch(&irqs, 1u, __ATOMIC_ACQ_REL);
    __atomic_store_n(&missRun, 0u, __ATOMIC_RELEASE);
    if (isProbing()) {
      setPhase(live);
      return true;
    }
    return false;
  }
  // An empty status word or an unassigned vector reached the line; the SPI line's guard does the disabling.
  void stray(uint32_t unassigned)
  {
    if (unassigned) {
      __atomic_or_fetch(&unassignedBits, unassigned, __ATOMIC_RELAXED);
      __atomic_add_fetch(&unassignedIrqs, 1, __ATOMIC_RELAXED);
    }
    __atomic_add_fetch(&strays, 1u, __ATOMIC_RELAXED);
  }

  // A live slice ran out with no delivered interrupt (the ladder's thread). `work`: the rings moved since the previous
  // look (completions arrived that no interrupt reported). Returns the phase after it.
  Phase sliceTimeout(bool work)
  {
    ++timeouts;
    if (!isLive()) return read();
    if (!work) return read();   // a quiet slice owes nothing: the miss run stands
    ++misses;
    if (__atomic_add_fetch(&missRun, 1u, __ATOMIC_ACQ_REL) >= missLimit) {
      setPhase(fallback);
      why = "the completions stopped arriving as interrupts";
      return read();
    }
    return live;
  }
  // The probe's window ran out with no interrupt at all.
  void probeExpired()
  {
    if (!isProbing()) return;
    setPhase(fallback);
    why = "no interrupt in the probe window";
  }
};

// Like dw_pcie_msi_init, enable the whole allocated group. A MASK bit of 1 suppresses that vector. The line is held for
// the boot after a successful attach, so subsequent passes re-arm only the receiver. The DBI writes are ordered.
template <class DbiWr, class Attach>
inline bool msixArmReceiver(Msix &msix, bool held, uint32_t nowMs, DbiWr wr, Attach attach)
{
  wr(kMsiRxIntrMask(kMsixCtrlCount - 1), kMsixRxEnableWord);   // hold delivery while clearing stale status
  wr(kMsiRxAddrLo, uint32_t(kMsixTargetAddr));
  wr(kMsiRxAddrHi, uint32_t(kMsixTargetAddr >> 32));
  wr(kMsiRxIntrStatus(kMsixCtrlCount - 1), kMsixRxEnableWord);
  msix.begin(true, nowMs);
  wr(kMsiRxIntrEnable(kMsixCtrlCount - 1), kMsixRxEnableWord);
  wr(kMsiRxIntrMask(kMsixCtrlCount - 1), 0);   // unmask after the probe is ready
  if (held || attach()) return true;
  wr(kMsiRxIntrEnable(kMsixCtrlCount - 1), 0);
  msix.begin(false, nowMs);
  return false;
}

// Clear the entire snapshot before EOI, including unassigned vectors. Count an empty or unexpected status once against
// the storm guard. Only the driver's assigned vectors can validate the probe or wake the ladder.
template <class Ack, class Stray, class Wake>
inline void msixDispatch(Msix &msix, uint32_t status, Ack ack, Stray stray, Wake wake)
{
  if (status) ack(status);
  const uint32_t dpMask = msix.dpMask();
  const uint32_t usedBits = kMsixNonDpBits | dpMask;
  const uint32_t unassigned = status & ~usedBits;
  if (!status || unassigned) {
    msix.stray(unassigned);
    stray();
  }
  const uint32_t used = status & usedBits;
  if (used) {
    msix.delivered(used, dpMask);
    wake();
  }
}

}  // namespace pianowifi
