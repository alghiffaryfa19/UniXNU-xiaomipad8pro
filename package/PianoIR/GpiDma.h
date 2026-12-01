// SPDX-License-Identifier: GPL-2.0-or-later
// The QUP2 GPI DMA engine (gpi_dma2, dma-controller@800000 of the pinned sm8750.dtsi:802-826) for SE15 TX: register
// map, ring math, TRE encoding and event decoding as facts + pure helpers (no I/O and no stores here; tests/ir_host.cpp
// asserts the values, the sequence lives in PianoIR.cpp). Sources, line-verified: pinned linux-sm8750-latest
// drivers/dma/qcom/gpi.c (registers 71-232, states 295-318, TREs 1702-1794, events 242-288, rings 1334-1436, allocs
// 1252-1332, doorbells 716-735, xlate 2085-2147, ee_offset 2197-2200), drivers/spi/spi-geni-qcom.c (MIN_WORD_LEN 33,
// word_len 478, oversampling 711-714, clock 145-175); the design is host-checks/20261201-pianoir/ANALYSIS-GPI.md §5-§7.
#ifndef PIANO_IR_GPI_DMA_H
#define PIANO_IR_GPI_DMA_H
#include <stdint.h>
#include <stddef.h>

namespace pianogpi {

// Register offsets from the GPI block top (= the DT window base minus kGpiEeOffset, gpi.c:2197-2200: the sm6350-class
// register pages live at window-0x10000; every offset below is >= 0x20000, inside the mapped 0x800000+0x60000 window).
// n = gpii instance, k = chid (0 = TX/out, 1 = RX/in).
constexpr uint32_t chCntxt0(uint32_t n, uint32_t k) { return 0x20000u + 0x4000u * n + 0x80u * k; }
constexpr uint32_t chDoorbell(uint32_t n, uint32_t k) { return 0x22000u + 0x4000u * n + 0x8u * k; }
constexpr uint32_t evCntxt0(uint32_t n) { return 0x21000u + 0x4000u * n; }
constexpr uint32_t evDoorbell(uint32_t n) { return 0x22100u + 0x4000u * n; }
constexpr uint32_t chCmd(uint32_t n) { return 0x23008u + 0x4000u * n; }
constexpr uint32_t evCmd(uint32_t n) { return 0x23010u + 0x4000u * n; }
constexpr uint32_t errorLog(uint32_t n) { return 0x23200u + 0x4000u * n; }
// GSI_EE_n_GSI_HW_PARAM_0 (ee 0: 0x20000 from the register top = PA 0x810000 on gpi_dma2; C175-EARLY-DEATH-RCA 2026-12-02
// §7): the engine's topology word - a live engine reports its channel/GPII count (nonzero), an orphaned or clamped window
// reads 0. gpiUp's read-only life check refuses on 0 BEFORE any store: the CHSTATE survey's zero reads cannot distinguish
// a dead window from a genuinely-free one (orphaned reads return 0), this probe can.
constexpr uint32_t kHwParam0 = 0x20000u;
constexpr uint32_t chScratch0(uint32_t n, uint32_t k) { return 0x20060u + 0x4000u * n + 0x80u * k; }
constexpr uint32_t chQos(uint32_t n, uint32_t k) { return 0x2005cu + 0x4000u * n + 0x80u * k; }
// Context-register word offsets within a ring context block (gpi.c:121-136, enum CNTXT_OFFS).
constexpr uint32_t cRLength = 0x4, cRingBaseLsb = 0x8, cRingBaseMsb = 0xc, cRingRpLsb = 0x10, cRingRpMsb = 0x14,
                   cRingWpLsb = 0x18, cRingWpMsb = 0x1c, cIntMod = 0x20, cMsiLsb = 0x28, cMsiMsb = 0x2c,
                   cRpUpdateLsb = 0x30, cRpUpdateMsb = 0x34;
// The driver's per-command wait (gpi.c:232, CMD_TIMEOUT_MS): the bring-up polls' bound.
constexpr uint32_t kCmdTimeoutUs = 250000;

// CNTXT_0 fields and the channel/event command opcodes (gpi.c:72-101, 108-119, 295-318).
constexpr uint32_t c0ElSize = 0xffu << 24, c0ChState = 0xfu << 20, c0ErIdx = 0x1fu << 14, c0Dir = 1u << 3,
                   c0Proto = 0x7u, ev0IntType = 1u << 16, ev0ChType = 0x7u;
constexpr uint32_t cmdOpcode = 0xffu << 24, cmdChid = 0xffu;
inline uint32_t chCmdWord(uint32_t opcode, uint32_t chid) { return (opcode << 24) | (chid & cmdChid); }
enum : uint32_t { chAlloc = 0, chStart = 1, chStop = 2, chReset = 9, chDealloc = 10 };
enum : uint32_t { stateNotAllocated = 0, stateAllocated = 1, stateStarted = 2, stateStopped = 3,
                  stateStopInProc = 4, stateError = 0xf };
inline uint32_t stateOf(uint32_t cntxt0) { return (cntxt0 & c0ChState) >> 20; }
// CH_SCRATCH_0 (gpi.c:210-216): the pair chid, the protocol and the SE the channel serves.
inline uint32_t scratch0(uint32_t pairChid, uint32_t proto, uint32_t seid) {
  return (pairChid << 16) | (proto << 4) | seid;
}

// TREs (gpi.c:20-67): 4 packed dwords, type in dword3[23:16]; flags CHAIN/IEOB/IEOT/BEI/LINK.
constexpr uint32_t treType = 0xffu << 16, treChain = 1u << 0, treIeob = 1u << 8, treIeot = 1u << 9,
                   treBei = 1u << 10, treLink = 1u << 11;
enum : uint32_t { typeDma = 0x10, typeImmDma = 0x11, typeGo = 0x20, typeConfig0 = 0x22 };
// SPI CONFIG0 (gpi.c:34-44) and GO (gpi.c:47-52) fields; DMA/Immediate lengths (gpi.c:67-68).
constexpr uint32_t c0WordSz = 0x1fu, c0Loopback = 1u << 8, c0Cs = 1u << 11, c0Cpha = 1u << 12, c0Cpol = 1u << 13,
                   c0TxPack = 1u << 24, c0RxPack = 1u << 25, c0ClkDiv = 0xfffu, c0ClkSrc = 0xfu << 16;
constexpr uint32_t goCmd = 0x1fu, goCs = 0x7u << 8, goFrag = 1u << 26, goRxLen = 0xffffffu;
constexpr uint32_t dmaLen = 0xffffffu, immLen = 0xfu;
enum : uint32_t { spiCmdTx = 1 };   // SPI_TX_ONLY (spi-geni-qcom.c:64)

// The SE15 TX burst's TRE values (ANALYSIS-GPI §5, gpi_create_spi_tre gpi.c:1702-1794): SPI mode 0, 8-bit words
// (word_sz 4 = bits - MIN_WORD_LEN 4, spi-geni-qcom.c:337/478), packing on, the XO 19.2 MHz level-0 clock with
// divider 10 (get_spi_clk_cfg, oversampling 1 on QUP v>=2: div = DIV_ROUND_UP(19200000, 1920000)).
struct SpiTxCfg {
  uint32_t wordLenMinus4 = 4;   // 8-bit words
  uint32_t clkDiv = 10, clkSrc = 0;
  uint32_t cs = 0;              // the engine's single CS
  uint32_t frag = 0;            // cs_change 0: CS deasserts after the burst
};
struct Tre { uint32_t d[4]; };
constexpr uint32_t kChRingBytes = 1024;   // 64 TREs * 16 (gpi.c:240, CHAN_TRES)
constexpr uint32_t kEvRingBytes = 4096;   // 64 << EV_FACTOR 2 EREs * 16 (gpi.c:238, 1923)
constexpr uint32_t kElBytes = 16;
constexpr uint32_t kBurstTres = 3;        // CONFIG0 + GO + DMA (MAX_TRE, gpi.c:521)

inline Tre config0(const SpiTxCfg &c)
{
  return {{c.wordLenMinus4 | c0TxPack | c0RxPack, 0, c.clkDiv | (c.clkSrc << 16), (typeConfig0 << 16) | treChain}};
}
inline Tre go(const SpiTxCfg &c)
{
  return {{c.frag << 26 | c.cs << 8 | spiCmdTx, 0, 0, (typeGo << 16) | treChain}};
}
inline Tre dma(uint64_t pa, uint32_t len)
{
  return {{uint32_t(pa), uint32_t(pa >> 32), len & dmaLen, (typeDma << 16) | treIeot}};
}
// The Immediate-DMA form (gpi.c:1766-1777): the data inline in dword0/1, len <= 8; the B.4 probe's shortest burst.
inline Tre immDma(const uint8_t *bytes, uint32_t len)
{
  Tre t = {{0, 0, len & immLen, (typeImmDma << 16) | treIeot}};
  for (uint32_t i = 0; i < len && i < 8; ++i) (reinterpret_cast<uint8_t *>(t.d))[i] = bytes[i];
  return t;
}

// Ring advance and occupancy (gpi.c:1334-1363, 1390-1424: the base is physically len-aligned, len a power of 2, and one
// element stays reserved between the WP and the RP). pos/base are the ring's virtual addresses, len its byte length.
inline uintptr_t ringNext(uintptr_t pos, uintptr_t base, uint32_t len)
{
  pos += kElBytes;
  return pos >= base + len ? base : pos;
}
inline uint32_t ringAvail(uintptr_t wp, uintptr_t rp, uintptr_t base, uint32_t len)
{
  uint32_t behind = wp >= rp ? uint32_t(rp - base) + uint32_t(base + len - wp) : uint32_t(rp - wp);
  return behind / kElBytes - 1u;
}

// The completion event element (xfer_compl_event, gpi.c:242-249, __packed: ptr 0..7, length 8..10, code 11, status
// 12..13, type 14, chid 15). The engine delivers it into the event ring when a burst finishes.
struct __attribute__((packed)) Event {
  uint64_t ptr;                // the ring address of the last TRE processed
  uint32_t length : 24;        // bytes moved
  uint8_t code;                // gpi.c:225-230
  uint16_t status;
  uint8_t type;                // gpi.c:276-281
  uint8_t chid;
};
static_assert(sizeof(Event) == 16, "gpi event element layout");
enum : uint8_t { evTypeXferComplete = 0x22, evTypeImmData = 0x30, evTypeQupNotif = 0x31, evTypeStale = 0xff };
enum : uint8_t { tceSuccess = 1, tceEot = 2, tceEob = 4, tceUnexpErr = 16 };
inline bool eventOk(const Event &e) { return e.type == evTypeXferComplete && (e.code == tceSuccess || e.code == tceEot); }
// The "this burst" discriminator (ANALYSIS-GPI §7 step 10): the completion must point at the burst's DMA TRE ring
// address and carry the TX chid.
inline bool eventMatches(const Event &e, uint64_t trePa) { return e.ptr == trePa && e.chid == 0; }

// The GPII the apps EE gets (gpi_find_avail_gpii, gpi.c:2108-2147): the first masked gpii whose two channel states
// read not-allocated. ~0u when none is free (the caller refuses without writing anything). chstate(n, k) reads the
// CHSTATE field of gpii n's chid k.
template <class Rd>
uint32_t gpiiFromMask(uint32_t mask, Rd chstate)
{
  for (uint32_t n = 0; n < 32; ++n) {
    if (!(mask & (1u << n))) continue;
    if (!chstate(n, 0) && !chstate(n, 1)) return n;
  }
  return ~0u;
}

}  // namespace pianogpi
#endif  // PIANO_IR_GPI_DMA_H
