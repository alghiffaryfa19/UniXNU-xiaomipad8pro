// SPDX-License-Identifier: GPL-2.0-or-later
// The IR bus of piano: QUP2 serial engine 7 ("SE15", spi@89c000, `xiaomi,piano-ir-spi` in the pinned piano DT) on GPIO28 MISO,
// 29 MOSI (the IR LED itself, active high), 30 CLK, 31 CS, and the clocks and pins that keep it running. Facts only (no I/O
// here, tests/ir_host.cpp checks that it carries no write path); sources are pinned in package/PianoIR/UPSTREAM:
//   GCC (0x100000, 0x60000): the QUP2 branch vote register 0x52010 (bit 0 wrapper core, 1 s-ahb, 2 m-ahb, 3 core-2x, 17
//     gcc_qupv3_wrap2_s7_clk; 0x52008 is QUP1's and belongs to PianoTouch), CBCRs (bit 31 the clock is off, bit 1 hardware-
//     gated) 0x23298 m-ahb, 0x2329c s-ahb, 0x232a0 core, 0x232b4 core-2x, 0x1e8a8 the s7 branch; the s7 RCG is CMD_RCGR 0x1e8b8
//     (CFG +4 [4:0] the halved divider 2d-1, [10:8] the source, [13:12] the M/N mode; M +8 and N +0xc with mnd_width 16 and
//     hid_width 5, N stored as ~(N - M); UPDATE bit 0 of CMD_RCGR, poll it clear; the sources 0 XO 19.2 MHz, 1 GPLL0 600 MHz,
//     6 GPLL0 even 300 MHz; unlike SE2's clock there is no separate SE divider: the GENI engine divides the RCG's rate itself)
//   TLMM (0x0f100000): the four pins' function 1 is qup2_se7, 6 mA (CTL[8:6] = 2), no bias (the DT's qup-spi7 states); the
//     idle state the DT asks for: gpio28/30/31 muxed back to plain GPIO at 2 mA bias-disable and gpio29 (MOSI) a GPIO output
//     driven LOW - MOSI low is the only IR-off state on this board (no regulator; the lamp supply is fixed)
//   SMMU (apps SMMU 0x15000000, 0x100000): QUP2's stream 0x423 is the wrapper's translated stream - Linux's GPI-DMA
//     path (the DT's iommus = <&apps_smmu 0x423 0x0>). PianoIR writes no SMMU entry; the bring-up survey only reads it
//   the lock word of 0x52010 is PianoA830's sm8750_gcc_vote_owner (0 free, else the holder's tag; compare-exchange ACQUIRE to
//     take, RELEASE to free, 10 us steps, at most ~50 ms); our tag is 0x49523031 ("IR01")
#ifndef PIANO_IR_BUS_H
#define PIANO_IR_BUS_H
#include <stdint.h>

namespace pianoir {

constexpr uint64_t kGcc = 0x100000, kGccBytes = 0x60000;
constexpr uint64_t kSe15 = 0x0089c000, kSe15Bytes = 0x4000;
constexpr uint64_t kQup2 = 0x008c0000, kQup2Bytes = 0x2000;
constexpr uint64_t kTlmm = 0x0f100000, kTlmmStride = 0x1000;
constexpr uint64_t kSmmu = 0x15000000, kSmmuBytes = 0x100000;
constexpr uint16_t kQup2Stream = 0x423;
// The QUP2 wrapper's GPI DMA engine (gpi_dma2, dma-controller@800000 in the pinned sm8750.dtsi:802-826): reg window
// 0x800000+0x60000, its register pages sit at window-0x10000 (the sm6350-class ee_offset, gpi.c:2197-2200), the apps EE's
// GPII instances are 1..4 (dma-channel-mask 0x1e, gpi.c:476/2083), and the engine's own fetch stream is 0x436 (the node's
// iommus, sm8750.dtsi:823) — 0x423 is the wrapper/SE-side stream the GPI lane never writes.
constexpr uint64_t kGpi2 = 0x00800000, kGpi2Bytes = 0x60000;
constexpr uint32_t kGpiEeOffset = 0x10000;
constexpr uint16_t kGpi2Stream = 0x436;
constexpr uint32_t kGpiiMask = 0x1e;   // GPII 1..4 available for the apps EE
constexpr uint32_t kSe15GpiSeid = 7;   // spi15's dmas cells (sm8750.dtsi:1337-1338): seid 7 = QUP2 SE7

constexpr uint32_t kGccVote = 0x52010;
enum : uint32_t { kVoteCore = 1u << 0, kVoteSAhb = 1u << 1, kVoteMAhb = 1u << 2, kVoteCore2x = 1u << 3, kVoteS7 = 1u << 17 };
constexpr uint32_t kVoteBits = kVoteCore | kVoteSAhb | kVoteMAhb | kVoteCore2x | kVoteS7;
// PianoIR's OWN bit in the shared word: bit 17 (the s7 branch). The four wrapper bits belong to their owners
// (PianoBluetooth's SE6 UART and the QUP2 users vote them in and out on their own schedule): PianoIR sets and
// clears ONLY kOwnVoteBits. Clearing kVoteBits stole the owners' votes at bring-up (run-c173dp-1652: the word
// went 00f3009f -> 00f10090 on-console, BT's SE6 froze mid-stream at that moment, and the machine froze at the
// first wrapper bring-up that walked the long-gated state - ANALYSIS-4).
constexpr uint32_t kOwnVoteBits = kVoteS7;
constexpr uint32_t kGccVoteTag = 0x49523031;   // "IR01", PianoIR's tag in PianoA830's GCC lock word
constexpr uint32_t kClockOff = 1u << 31, kHwCtl = 1u << 1;

// The transmit mode, a fact: spi-geni-qcom's table verbatim (spi_geni_init, spi-geni-qcom.c:716-737). A FIFO-
// capable engine runs FIFO PIO. A FIFO-disabled engine (IF_DISABLE=1) selects the GPI DMA owner mode ONLY when the
// boot argument piano-ir-gpi=1 opts in (absent or 0 keeps it off: the pad2 early-death, C175-EARLY-DEATH-RCA
// 2026-12-02 - gpiUp's first-ever write into the gpi window reset the SoC, so the lane is default-OFF and even an
// opted-in bring-up refuses a window that reads dead before storing anything). The SE-internal DMA master is never
// armed on either path; the only SMMU entry the GPI lane writes is the 0x436 bypass bank (ANALYSIS-GPI §3-§4: the
// engine's own fetch stream, the board-proven SmmuStream pattern). irUseFifo keeps its name for the callers;
// irUseGpi is the GPI gate.
inline bool irUseFifo(bool fifo_disabled) { return !fifo_disabled; }
inline bool irUseGpi(bool fifo_disabled, bool gpi_arg) { return fifo_disabled && gpi_arg; }

struct Branch {
  const char *name;
  uint32_t cbcr;
};
constexpr Branch kBranches[5] = {{"wrap2 m-ahb", 0x23298}, {"wrap2 s-ahb", 0x2329c}, {"wrap2 core", 0x232a0},
                                 {"wrap2 core-2x", 0x232b4}, {"wrap2 s7", 0x1e8a8}};
// A branch runs when its CLK_OFF bit is clear, or when it is hardware-gated (HW_CTL, bit 1: CLK_OFF then reads 1 while the
// bus idles), the same rule Se2Bus.h's branchOn uses.
inline bool branchOn(uint32_t cbcr) { return (cbcr & kHwCtl) || !(cbcr & kClockOff); }

// The s7 RCG: CMD_RCGR 0x1e8b8, CFG +4, M +8, N +0xc (~ (N - M)), UPDATE bit 0 of CMD_RCGR. When DFS is on (+0x14 bit 0) the
// rate GENI gets with CLK_SEL 0 is performance level 0's (CFG +0x1c, M +0x5c, N +0x9c, as se2Clock reads them); the program
// path of this driver writes CFG/M/N and the UPDATE bit of CMD_RCGR for the plain XO 19.2 MHz setting.
constexpr uint32_t kS7Rcg = 0x1e8b8;
constexpr uint32_t kRcgCfg = 0x4, kRcgM = 0x8, kRcgN = 0xc, kRcgUpdate = 1u << 0;
constexpr uint32_t kRcgDfsCmd = 0x14, kRcgDfsCfg = 0x1c, kRcgDfsM = 0x5c, kRcgDfsN = 0x9c;
constexpr uint32_t kRcgParentHz[8] = {19200000, 600000000, 0, 0, 0, 0, 300000000, 0};

// The rate of one CFG/M/~(N-M) set: parent / (halved + 1) with CFG[4:0] the halved divider (2d - 1, so the real divider is
// halved + 1 on the doubled parent), and parent * M / N when the M/N mode is on; 0 when the source is unknown or M/N is
// degenerate. The same rule rcgRate of Se2Bus.h applies to its divider field; the difference is only that SE2's clock then
// runs through a further SE divider, which s7 does not have.
inline uint32_t rcgRate(uint32_t cfg, uint32_t m, uint32_t notNMinusM)
{
  uint64_t hz = kRcgParentHz[(cfg >> 8) & 7];
  const uint32_t div = cfg & 0x1f, mode = (cfg >> 12) & 3;
  if (div) hz = hz * 2 / (div + 1);
  if (mode) {
    const uint32_t mm = m & 0xffff, n = ((~notNMinusM) & 0xffff) + mm;
    if (!mm || !n || mm > n) return 0;
    hz = hz * mm / n;
  }
  return uint32_t(hz);
}

struct IrClock {
  uint32_t cmd = 0, cfg = 0, m = 0, n = 0, dfs = 0;
  uint32_t sourceHz = 0;   // the RCG's output rate (what the GENI engine divides; no further divider on s7)
};
// read(offset) reads a GCC register. Read only: this helper never stores.
template <class Read>
IrClock irClock(Read rd)
{
  IrClock c;
  c.cmd = rd(kS7Rcg);
  c.dfs = rd(kS7Rcg + kRcgDfsCmd);
  // With DFS on, GENI CLK_SEL 0 gives performance level 0; else the CFG/M/N pair of the plain RCG2.
  const bool dfs = (c.dfs & 1u) != 0u;
  c.cfg = rd(kS7Rcg + (dfs ? kRcgDfsCfg : kRcgCfg));
  c.m = rd(kS7Rcg + (dfs ? kRcgDfsM : kRcgM));
  c.n = rd(kS7Rcg + (dfs ? kRcgDfsN : kRcgN));
  c.sourceHz = rcgRate(c.cfg, c.m, c.n);
  return c;
}

// ----------------------------------------------------------------------------------------------------- the pins (TLMM)
// Pin n at kTlmm + n * kTlmmStride: CTL (pull [1:0], function [5:2], drive [8:6] as mA / 2 - 1, output enable bit 9,
// eGPIO present bit 11, eGPIO enable bit 12), IO (bit 0 the pad's level, bit 1 the output latch). The bit layout is the one
// PianoTouch.cpp's pinCfg uses.
enum PinIndex : unsigned { kMiso, kMosi, kClk, kCs, kPins };
constexpr unsigned kGpio[kPins] = {28, 29, 30, 31};
constexpr uint32_t kCtl = 0x0, kIo = 0x4;
constexpr uint32_t kFunctionGpio = 0, kFunctionQup = 1, kDrive2mA = 0, kDrive6mA = 2, kNoPull = 0;
constexpr uint32_t kOe = 1u << 9, kEgpioPresent = 1u << 11, kEgpioEnable = 1u << 12;
inline uint32_t pinCfg(uint32_t found, uint32_t function, uint32_t drive, uint32_t pull, bool output)
{
  return (found & ~(0x3ffu | kEgpioEnable)) | (found & kEgpioPresent ? kEgpioEnable : 0) | pull | function << 2 | drive << 6 |
         (output ? kOe : 0);
}
inline uint32_t pinFunction(uint32_t ctl) { return (ctl >> 2) & 0xf; }
inline uint32_t pinDriveMa(uint32_t ctl) { return (((ctl >> 6) & 7) + 1) * 2; }
inline bool pinOutput(uint32_t ctl) { return (ctl & kOe) != 0u; }
// The DT's idle state: MOSI a GPIO output reading low at the pad (the IR-off state), the other three inputs.
inline bool mosiDark(uint32_t ctl, uint32_t io)
{
  return pinFunction(ctl) == kFunctionGpio && !(io & 1u) && pinOutput(ctl) && !(io & 2u) &&
         (!(ctl & kEgpioPresent) || (ctl & kEgpioEnable) != 0u);
}

}  // namespace pianoir
#endif
