// SPDX-License-Identifier: GPL-2.0-or-later
// Host test of PianoIR's portable part (IrWave.h, IrValidate.h, PianoIrMsg.h, IrBus.h, GpiDma.h, IrEncoders.h): the carrier
// arithmetic, the us->sample rounding, the MSB-first bitmap (checked against a recomputation written here, not against
// IrWave's own helpers), the segment splitter and its caps, the user-client argument validation, the boot-argument gate,
// the TX mode policy and the FIFO/GPI paths' bounded wait, the NEC golden frame through IrEncoders.h (a C header with an
// extern "C" guard, includable from C++), and the GPI facts (GpiDma.h): the SE15 TRE encoding against the ANALYSIS-GPI §5
// dword table, the ring wrap/avail math, the event decoding, and the gpii-from-mask selection - plus the FIFO TX sequence
// itself driven over a mocked SE register file (GeniSpi.c linked in): IF_DISABLE=1 bring-up in FIFO PIO, a 16 KiB NEC air
// frame through the watermark refills with no DMA register armed, and the wedged engine's bounded -ETIMEDOUT. The full
// mock-GPI sequence (bring-up/send/teardown over a simulated engine) lives in tests/gpi_host.cpp.
//   c++ -std=c++20 -Wall -Wextra -Werror -I.. -I../../PianoTouch -I../../PianoDwc3 -I../../include ir_host.cpp \
//       ../../PianoTouch/GeniSpi.c -o /tmp/ir_host && /tmp/ir_host
#include "GpiDma.h"
#include "IrBus.h"
#include "IrEncoders.h"
#include "IrValidate.h"
#include "IrWave.h"
#include "PianoIrMsg.h"

#include <cstdio>
#include <cstring>
#include <vector>
using namespace pianoir;

static int failures, checks;
#define CHECK(c)                                  \
  do {                                            \
    ++checks;                                     \
    if (!(c)) {                                   \
      std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); \
      ++failures;                                 \
    }                                             \
  } while (0)

// --------------------------------------------------------------------------------------------- independent waveform model
// A model written here from the protocol facts (not from IrWave.h): samples per duration = (us*1920+500)/1000, a pulse entry
// carries a carrier whose phase restarts at the entry's first sample, a space is low.
static std::vector<uint32_t> modelEntrySamples(const std::vector<uint32_t> &d)
{
  std::vector<uint32_t> s(d.size());
  for (size_t i = 0; i < d.size(); ++i) s[i] = (d[i] * 1920u + 500u) / 1000u;
  return s;
}

static bool modelBit(const std::vector<uint32_t> &d, uint32_t period, uint32_t high, uint32_t i)
{
  uint32_t at = 0;
  const std::vector<uint32_t> s = modelEntrySamples(d);
  for (size_t e = 0; e < s.size(); ++e) {
    if (i < at + s[e]) {
      if (e & 1u) return false;                       // a space entry: low
      return (i - at) % period < high;                // the pulse entry's carrier, phase from the entry's start
    }
    at += s[e];
  }
  return false;
}

// The bit of local sample li in a synthesized word array (the same bit the engine shifts out at MSB-first bytes).
static int wireBitOf(const uint32_t *words, uint32_t li) { return int((words[li / 32u] >> (31u - (li & 31u))) & 1u); }

// The bit of a wire byte at a local sample index (MSB-first bytes, exactly as the 8-bit SPI path shifts them out).
static int wireBit(const uint8_t *bytes, uint32_t li) { return (bytes[li >> 3] >> (7u - (li & 7u))) & 1; }

// -------------------------------------------------------------------------------------------- 1. carrier period and duty
static void testCarrier()
{
  CHECK(carrierPeriod(38000) == 51);
  CHECK(carrierPeriod(30000) == 64);   // (1920000 + 15000) / 30000 = 64.5 -> 64
  CHECK(carrierPeriod(56000) == 34);   // (1920000 + 28000) / 56000 = 34.8 -> 34
  CHECK(carrierPeriod(33000) == 58);   // (1920000 + 16500) / 33000 = 58.7 -> 58 (DIV_ROUND_CLOSEST)
  CHECK(highSamples(51, 40) == 20);
  CHECK(highSamples(51, 99) == 50);    // 50 < 51: valid
  CHECK(highSamples(51, 1) == 0);      // 0 high samples: every legal carrier at duty 1 is rejected
  const uint32_t one[1] = {1000};
  IrStream st;
  CHECK(irStreamBuild(one, 1, 38000, 1, &st) == -22);
  CHECK(irStreamBuild(one, 1, 38000, 99, &st) == 0 && st.high == 50 && st.period == 51);
  CHECK(irStreamBuild(one, 1, 38000, 100, &st) == -22);   // duty 100 beyond kDutyMax
  CHECK(irStreamBuild(one, 1, 30000, 1, &st) == -22);     // duty 1 at 30 kHz too: high 0
}

// ------------------------------------------------------------------------------------------ 2. microsecond to sample
static void testSamples()
{
  CHECK(usToSamples(1) == 2);
  CHECK(usToSamples(1000) == 1920);
  CHECK(usToSamples(9000) == 17280);
  CHECK(usToSamples(560) == 1075);
  CHECK(usToSamples(4500) == 8640);
  CHECK((modelEntrySamples(std::vector<uint32_t>{9000, 4500, 560}) == std::vector<uint32_t>{17280, 8640, 1075}));   // the model agrees
}

// ------------------------------------------------------------------------------------------- 3. the sample bitmap
static void testBitmap()
{
  // NEC leader: a 9000 us pulse at 38 kHz / 40 %: 17280 samples = 540 words.
  const std::vector<uint32_t> leader{9000};
  IrStream st;
  CHECK(irStreamBuild(leader.data(), 1, 38000, 40, &st) == 0);
  CHECK(st.totalSamples == 17280 && st.period == 51 && st.high == 20);
  uint32_t words[2048] = {};
  IrSegment seg = {0, st.totalSamples, 0, true};
  CHECK(irSynthSegment(st, seg, words, 2048) == 3072);    // 2160 raw bytes zero-padded to the 1024 boundary: 3072
  // word 0 independently: the first 20 samples of the period high -> bits 31..12 set, the rest low
  uint32_t w0 = 0;
  for (uint32_t i = 0; i < 32; ++i)
    if (modelBit(leader, 51, 20, i)) w0 |= 1u << (31u - i);
  CHECK(w0 == 0xFFFFF000u);
  CHECK(words[0] == w0);
  CHECK(((words[0] >> (31u - 20u)) & 1u) == 0u);          // sample 20 (bit 11) clear
  // every bit of the head and of the tail against the model (recomputation, not trust)
  for (uint32_t li = 0; li < seg.samples; ++li) {
    const int got = wireBitOf(words, li);
    if (li < 300 || (li > 17200 && li < 17280))
      CHECK(got == (modelBit(leader, 51, 20, li) ? 1 : 0));
  }
  // sample 51 (the second period's first sample): high in the model and in the synth; samples 51..70 are the high run
  CHECK(modelBit(leader, 51, 20, 51));
  CHECK(wireBitOf(words, 51) == 1);
  CHECK(wireBitOf(words, 70) == 1);
  CHECK(wireBitOf(words, 71) == 0);
  // the idle-low tail: words past the last sample are zero; the total is padded to the 1024 boundary
  for (uint32_t w = (seg.samples + 31u) / 32u; w < 3072 / 4u; ++w) CHECK(words[w] == 0u);
  CHECK(3072u % kSegmentPadTo == 0u);
  // the big-endian byte stream the engine sends: word 0's first byte is 0xFF (bits 31..24 high)
  uint8_t bytes[3072] = {};
  irWireBytes(words, 3072 / 4u, bytes);
  CHECK(bytes[0] == 0xFFu && bytes[1] == 0xFFu && bytes[2] == 0xF0u && bytes[3] == 0x00u);   // word 0, big-endian
  CHECK(wireBit(bytes, 0) == 1 && wireBit(bytes, 20) == 0);
  // a 1000 us space between two pulses contributes zero bits, and the phase restarts at the next pulse
  const std::vector<uint32_t> three{9000, 1000, 560};
  IrStream st2;
  CHECK(irStreamBuild(three.data(), 3, 38000, 40, &st2) == 0);
  uint32_t w2[2048] = {};
  IrSegment seg2 = {0, st2.totalSamples, 0, true};
  CHECK(irSynthSegment(st2, seg2, w2, 2048) > 0);
  for (uint32_t li = 17280; li < 17280 + 1920; ++li)      // the whole space: every bit low
    CHECK(wireBitOf(w2, li) == 0);
  for (uint32_t li = 19200; li < 19200 + 20; ++li)        // the trailing pulse restarts its period: first 20 high
    CHECK(wireBitOf(w2, li) == 1);
  CHECK(modelBit(three, 51, 20, 19199) == false);         // the last space sample is low in the model too
}

// --------------------------------------------------------------------------------------- 4. the segment splitter
static void testSplit()
{
  // 1023 entries of 800 us (512 pulses, 511 spaces): 1023*1536 = 1571328 samples, 196416 bytes of wire: several segments.
  std::vector<uint32_t> d(1023, 800);
  IrStream st;
  CHECK(irStreamBuild(d.data(), 1023, 38000, 40, &st) == 0);
  CHECK(st.totalSamples == 1023u * 1536u);
  IrSegment segs[kMaxSegments];
  unsigned n = 0;
  CHECK(irSplitSegments(st, segs, kMaxSegments, &n) == 0);
  CHECK(n >= 2 && n <= kMaxSegments);                     // within the documented total cap
  uint32_t total = 0;
  for (unsigned i = 0; i < n; ++i) {
    CHECK(segs[i].bytes <= kMaxSegmentBytes);
    CHECK(segs[i].bytes % kSegmentPadTo == 0u);           // every segment zero-padded to the 1024 boundary
    CHECK(segs[i].startsWithPulse);                       // every segment starts with a pulse (space->pulse cuts)
    total += segs[i].samples;
  }
  CHECK(total == st.totalSamples);                        // the segments cover the whole stream, no gaps or overlaps
  // concatenation reproduces the full sample stream: known indices of every segment against the model
  uint32_t words[kMaxSegmentBytes / 4u];
  for (unsigned i = 0; i < n; ++i) {
    CHECK(irSynthSegment(st, segs[i], words, kMaxSegmentBytes / 4u) == int(segs[i].bytes));
    const uint32_t known[] = {0, 1, segs[i].samples / 2u, segs[i].samples - 1u};
    for (uint32_t li : known)
      CHECK(wireBitOf(words, li) == (modelBit(d, st.period, st.high, segs[i].firstSample + li) ? 1 : 0));
  }
  // an oversized single entry is split inside it: one 20 ms pulse + one 300 ms space + one 9 ms pulse (~329 ms of wire)
  const std::vector<uint32_t> big{20000, 300000, 9000};
  IrStream st2;
  CHECK(irStreamBuild(big.data(), 3, 38000, 40, &st2) == 0);
  IrSegment segs2[kMaxSegments];
  unsigned n2 = 0;
  CHECK(irSplitSegments(st2, segs2, kMaxSegments, &n2) == 0);   // 631680 samples: the space alone needs its own segments
  CHECK(n2 >= 2);
  unsigned tot = 0;
  for (unsigned i = 0; i < n2; ++i) {
    CHECK(segs2[i].bytes <= kMaxSegmentBytes);
    tot += segs2[i].samples;
  }
  CHECK(tot == st2.totalSamples);
  CHECK(segs2[0].startsWithPulse);                        // the first segment starts with the pulse (others may not: the
                                                          // documented oversized-space exception)
  // the total cap: 1023 entries of 500000 us each need far more than kMaxSegments segments
  std::vector<uint32_t> huge(kMaxDurations - 1, 500000);
  IrStream st3;
  CHECK(irStreamBuild(huge.data(), kMaxDurations - 1, 38000, 40, &st3) == 0);
  IrSegment segs3[kMaxSegments];
  unsigned n3 = 0;
  CHECK(irSplitSegments(st3, segs3, kMaxSegments, &n3) == -22);   // beyond the documented 8-segment cap: -EINVAL
  // a wire that fits one segment stays one segment (a full NEC frame, ~67.5 ms, ~130k samples)
  uint32_t nec[IR_NEC_ENTRIES];
  const int cnt = ir_nec_frame(0x04, 0x08, nec);
  IrStream st4;
  CHECK(cnt == IR_NEC_ENTRIES);
  CHECK(irStreamBuild(nec, unsigned(cnt), 0, 0, &st4) == 0);
  IrSegment segs4[kMaxSegments];
  unsigned n4 = 0;
  CHECK(irSplitSegments(st4, segs4, kMaxSegments, &n4) == 0 && n4 == 1 && segs4[0].bytes <= kMaxSegmentBytes);
}

// ------------------------------------------------------------------------------------ 5. the user-client validation
static void testValidate()
{
  PianoIrTxIn in;
  memset(&in, 0, sizeof in);
  in.count = 1;
  in.durationsUs[0] = 13;
  uint32_t carrier = 0, duty = 0;
  CHECK(irCheckTxIn(&in, &carrier, &duty) == 0 && carrier == kCarrierDefaultHz && duty == kDutyDefault);   // defaults applied
  PianoIrTxIn bad = in;
  bad.reserved = 1;                                       // the reserved word must be zero
  CHECK(irCheckTxIn(&bad, &carrier, &duty) == -22);
  bad = in;
  bad.count = 0;
  CHECK(irCheckTxIn(&bad, &carrier, &duty) == -22);
  bad = in;
  bad.count = 2;                                          // even count
  CHECK(irCheckTxIn(&bad, &carrier, &duty) == -22);
  bad = in;
  bad.count = kMaxDurations + 1;                          // 1025
  CHECK(irCheckTxIn(&bad, &carrier, &duty) == -22);
  bad = in;
  bad.carrierHz = 29000;
  CHECK(irCheckTxIn(&bad, &carrier, &duty) == -22);
  bad = in;
  bad.carrierHz = 57000;
  CHECK(irCheckTxIn(&bad, &carrier, &duty) == -22);
  bad = in;
  bad.dutyPct = 101;
  CHECK(irCheckTxIn(&bad, &carrier, &duty) == -22);
  bad = in;
  bad.durationsUs[0] = 0;
  CHECK(irCheckTxIn(&bad, &carrier, &duty) == -22);
  bad = in;
  bad.durationsUs[0] = kMaxDurationUs + 1;                // 500001 us, beyond the documented bound
  CHECK(irCheckTxIn(&bad, &carrier, &duty) == -22);
  CHECK(sizeof(PianoIrTxIn) == 4u * (4u + 1024u));        // the sizes the CLI and the kext must agree on
  CHECK(sizeof(PianoIrTxOut) == 4u * 8u);
}

// --------------------------------------------------------------------------------------------------- 6. the gate
static void testGate()
{
  CHECK(irTransmitDecision(0) == -19);                    // -ENODEV before any bus action
  CHECK(irTransmitDecision(1) == 0);
  CHECK(irGateOpen(1) && irGateOpen(2));
  CHECK(irLevelClamped(2) == 1 && irLevelClamped(9) == 1);   // only level 1 exists; a bigger level clamps to 1
  // IrBus.h is read-only by construction: irClock reads through the lambda only. The plain RCG2 (no DFS): CFG source 0 (XO
  // 19.2 MHz), halved divider 0 -> rate = parent / (halved + 1); M/N mode off.
  uint32_t regs[(kS7Rcg + kRcgDfsN) / 4u + 8] = {};   // a fake GCC window big enough to hold the whole s7 RCG block
  regs[kS7Rcg / 4u] = 0x80000000u;                        // CMD_RCGR as found (root off)
  regs[(kS7Rcg + kRcgCfg) / 4u] = 0x00000000u;            // CFG: source 0, no halved divider, M/N mode off
  regs[(kS7Rcg + kRcgM) / 4u] = 0x00010000u;
  regs[(kS7Rcg + kRcgN) / 4u] = 0x0000ffffu;              // ~(N - M), M = N
  unsigned reads = 0;
  IrClock c = irClock([&](uint32_t off) { ++reads; return regs[off / 4u]; });
  CHECK(reads > 0 && c.sourceHz == 19200000u);
  // DFS on: GENI CLK_SEL 0 gets performance level 0 (+0x1c / +0x5c / +0x9c), as se2Clock reads them
  regs[(kS7Rcg + kRcgDfsCmd) / 4u] = 1u;
  regs[(kS7Rcg + kRcgDfsCfg) / 4u] = 0x00000100u;         // source 1 (GPLL0 600 MHz), no divider
  IrClock d = irClock([&](uint32_t off) { return regs[off / 4u]; });
  CHECK(d.sourceHz == 600000000u);
  CHECK(branchOn(0x80000002u) && !branchOn(0x80000000u) && branchOn(0x00000000u));
  CHECK(kVoteBits == ((1u << 0) | (1u << 1) | (1u << 2) | (1u << 3) | (1u << 17)));
  CHECK(kGccVoteTag == 0x49523031u);                      // "IR01"
  CHECK(kQup2Stream == 0x423);
  CHECK(kGccVote == 0x52010);                             // QUP2's; 0x52008 is PianoTouch's QUP1 and not ours
  CHECK(kMaxSegmentBytes == 32768 && kSegmentPadTo == 1024 && kMaxDurations == 1024 && kSampleHz == 1920000);
}

// ------------------------------------------------------------------ 7. the TX mode and the FIFO path's bounded wait
static void testModePollLimit()
{
  // the mode policy (IrBus.h): spi-geni-qcom's table verbatim - a FIFO-disabled engine runs GPI DMA (irUseGpi), a
  // FIFO-capable one runs FIFO PIO (irUseFifo); the two answers are complements. Since the pad2 early-death
  // (C175-EARLY-DEATH-RCA 2026-12-02) the GPI side is ALSO default-off: ONLY an explicit piano-ir-gpi=1 selects it.
  CHECK(!irUseFifo(true) && irUseGpi(true, true));    // IF_DISABLE=1 + the opt-in: GPI DMA
  CHECK(irUseFifo(false) && !irUseGpi(false, true));  // FIFO-capable (BT's SE6 shape): FIFO untouched
  CHECK(!irUseGpi(true, false));                      // IF_DISABLE=1 WITHOUT the opt-in: the lane stays off
  CHECK(!irUseGpi(false, false));
  // the 16 KiB NEC air frame: one segment, and its poll limit covers twice the wire time plus the 100 ms margin
  uint32_t nec[IR_NEC_ENTRIES];
  CHECK(ir_nec_frame(0x04, 0x08, nec) == IR_NEC_ENTRIES);
  IrStream st;
  CHECK(irStreamBuild(nec, IR_NEC_ENTRIES, 0, 0, &st) == 0);
  IrSegment segs[kMaxSegments];
  unsigned n = 0;
  CHECK(irSplitSegments(st, segs, kMaxSegments, &n) == 0 && n == 1 && segs[0].bytes <= kMaxSegmentBytes);
  const unsigned limit = irFifoPollLimitUs(segs[0].bytes);
  const uint64_t wireSegmentUs = uint64_t(segs[0].bytes) * 8ull * 1000000ull / kSampleHz;
  CHECK(limit == unsigned(100000u + 2u * wireSegmentUs));   // the formula: margin + twice the wire
  CHECK(limit >= 2u * st.wireUs + 100000u);                 // the whole frame's wire is inside one segment here
  // the whole send's worst case: kMaxSegments full-size segments, every one waited out - bounded under 3 s, far from
  // the boot-guard watchdog's 32 s bite (a wedged FIFO returns -ETIMEDOUT, it never holds the caller near it)
  const unsigned full = irFifoPollLimitUs(kMaxSegmentBytes);
  CHECK(full == 100000u + 2u * unsigned(uint64_t(kMaxSegmentBytes) * 8ull * 1000000ull / kSampleHz));
  CHECK(uint64_t(kMaxSegments) * full < 3000000ull);
}

// ----------------------------------------------------------------------- NEC golden frame through the C encoder header
static void testNecGolden()
{
  uint32_t us[IR_NEC_ENTRIES];
  CHECK(ir_nec_frame(0x04, 0x08, us) == IR_NEC_ENTRIES);
  // independently computed from the spec constants: 0x04 LSB first = 0,0,1,0,0,0,0,0; ~0xFB = 1,1,0,1,1,1,1,1;
  // 0x08 LSB first = 0,0,0,1,0,0,0,0; ~0xF7 = 1,1,1,0,1,1,1,1
  const bool bits[32] = {
      false, false, true, false, false, false, false, false,     // address 0x04
      true, true, false, true, true, true, true, true,           // ~address 0xFB
      false, false, false, true, false, false, false, false,     // command 0x08
      true, true, true, false, true, true, true, true,           // ~command 0xF7
  };
  uint32_t want[IR_NEC_ENTRIES];
  unsigned k = 0;
  want[k++] = 9000;
  want[k++] = 4500;
  for (unsigned b = 0; b < 32; ++b) {
    want[k++] = 560;
    want[k++] = bits[b] ? 1690 : 560;
  }
  want[k++] = 560;
  CHECK(k == IR_NEC_ENTRIES);
  for (unsigned i = 0; i < IR_NEC_ENTRIES; ++i) CHECK(us[i] == want[i]);
}

// --------------------------------------------------- 8. the TX sequence against the SE register mock (FIFO PIO)
// GeniSpi.c linked in and driven over a mocked register file: bring-up with IF_DISABLE=1 (the tablet's state, the
// spi-geni-qcom fallthrough), a 16 KiB NEC air frame shifted out through watermark refills - with no DMA master armed
// and no SMMU-style shortcut anywhere - and the wedged engine's bounded -ETIMEDOUT (cancel/abort, snap, still no DMA).
namespace {
struct SeMock {
  uint32_t regs[0x1000 / 4];
  unsigned fifoWords;        // words written to SE_GENI_TX_FIFOn (4 bytes each)
  uint32_t lenBytes;         // SE_SPI_TX_TRANS_LEN
  bool armed, silent;        // armed: M_CMD0 written; silent: the engine never raises an interrupt source
  bool dmaModeEnSeen;        // SE_GENI_DMA_MODE_EN ever written with GENI_DMA_MODE_EN
  unsigned dmaArmWrites;     // writes to any SE_DMA_{TX,RX}_{PTR_L,H,ATTR,LEN,IRQ_EN_SET}
  unsigned gsiEventNonZero;  // nonzero SE_GSI_EVENT_EN writes
  int wmLast;                // last SE_GENI_TX_WATERMARK_REG write (-1 none)
  uint32_t mcmd0;
  unsigned cancelWrites, abortWrites;
};
SeMock gSe;
uint32_t seMockRd(void *ctx, uint32_t reg)
{
  SeMock *m = static_cast<SeMock *>(ctx);
  switch (reg) {
    case 0x068: return 0x00010100u;   // GENI_FW_REVISION_RO: protocol 1 (SPI)
    case 0x064: return 1u;            // GENI_IF_DISABLE_RO: the FIFO interface is disabled (the tablet as found)
    case 0x040: return 0u;            // SE_GENI_STATUS: idle
    case 0xe24: return (32u << 24) | (16u << 16);   // SE_HW_PARAM_0: 32-bit words, TX FIFO depth 16
    case 0x004: return 0x300a0000u;   // QUPV3_HW_VER_REG: major 3, minor 10 (the 0xff0000 depth mask)
    case 0x800: return 0u;            // SE_GENI_TX_FIFO_STATUS: the mock engine drains as it shifts
    case 0x610:                       // SE_GENI_M_IRQ_STATUS
      if (m->silent) return 0u;
      if (m->armed && m->fifoWords * 4u < m->lenBytes) return 1u << 30;   // TX FIFO watermark: refill
      if (m->armed) return 1u << 0;                                       // M_CMD_DONE
      return 0u;
    default: return m->regs[(reg & 0xffcu) / 4u];
  }
}
void seMockWr(void *ctx, uint32_t reg, uint32_t v)
{
  SeMock *m = static_cast<SeMock *>(ctx);
  switch (reg) {
    case 0x700: ++m->fifoWords; break;      // SE_GENI_TX_FIFOn: one FIFO word
    case 0x26c: m->lenBytes = v; break;     // SE_SPI_TX_TRANS_LEN
    case 0x600: m->mcmd0 = v; m->armed = true; break;   // SE_GENI_M_CMD0
    case 0x258: if (v & 1u) m->dmaModeEnSeen = true; break;   // SE_GENI_DMA_MODE_EN
    case 0x80c: m->wmLast = int(v); break;  // SE_GENI_TX_WATERMARK_REG
    case 0x604: if (v & (1u << 2)) ++m->cancelWrites;   // SE_GENI_M_CMD_CTRL_REG: CANCEL / ABORT
                if (v & (1u << 1)) ++m->abortWrites;
                m->armed = false; break;
    case 0xc30: case 0xc34: case 0xc38: case 0xc3c: case 0xc4c:   // the DMA master's arm registers
    case 0xd30: case 0xd34: case 0xd38: case 0xd3c: case 0xd4c: ++m->dmaArmWrites; break;
    case 0xe18: if (v) ++m->gsiEventNonZero; break;   // SE_GSI_EVENT_EN
    default: break;
  }
  m->regs[(reg & 0xffcu) / 4u] = v;
}
void seMockDelay(void *, unsigned) {}

// bring-up + the clock, as PianoIR's geniUp/transmitLocked drive them (use_dma 0, allow_fifo_disabled from irUseFifo)
int mockUp(struct geni_spi *s)
{
  memset(&gSe, 0, sizeof gSe);
  memset(s, 0, sizeof *s);
  s->se = {&gSe, seMockRd, seMockWr, seMockDelay};
  s->wrapper = {&gSe, seMockRd, seMockWr, seMockDelay};
  int rc = geni_spi_read_info(s);
  if (!rc) {
    s->use_dma = 0;
    s->allow_fifo_disabled = 1;   // geniUp's wiring: init's config-only writes run on both modes (IrBus.h irUseGpi
    rc = geni_spi_init(s);        // picks the transmit path; this test drives the FIFO transfer over a FIFO mock)
  }
  if (!rc) rc = geni_spi_setup(s, 0, 0);
  if (!rc) rc = geni_spi_set_clock(s, kSampleHz, 19200000u, 0);
  return rc;
}
}  // namespace

static void testFifoRegisterMock()
{
  struct geni_spi s;
  CHECK(mockUp(&s) == 0);
  CHECK(s.info.fifo_disabled == 1);                       // the mock engine reads as the tablet does
  CHECK(!gSe.dmaModeEnSeen && gSe.gsiEventNonZero == 0);  // bring-up armed no DMA mode, no GSI events
  // the 16 KiB NEC air frame through the FIFO: watermark refills to M_CMD_DONE, no DMA register touched
  uint32_t nec[IR_NEC_ENTRIES];
  CHECK(ir_nec_frame(0x04, 0x08, nec) == IR_NEC_ENTRIES);
  IrStream st;
  CHECK(irStreamBuild(nec, IR_NEC_ENTRIES, 0, 0, &st) == 0);
  IrSegment segs[kMaxSegments];
  unsigned n = 0;
  CHECK(irSplitSegments(st, segs, kMaxSegments, &n) == 0 && n == 1);
  uint32_t words[kMaxSegmentBytes / 4u];
  const int synth = irSynthSegment(st, segs[0], words, kMaxSegmentBytes / 4u);
  CHECK(synth == int(segs[0].bytes) && synth > 16000);    // the "16 KiB" air frame
  uint8_t wire[kMaxSegmentBytes];
  irWireBytes(words, unsigned(synth) / 4u, wire);
  s.poll_limit = irFifoPollLimitUs(unsigned(synth));
  const int rc = geni_spi_transfer(&s, wire, nullptr, unsigned(synth), 0);
  CHECK(rc == 0);
  CHECK(gSe.fifoWords * 4u == unsigned(synth));           // every byte handed to the (mock) FIFO
  CHECK(gSe.fifoWords > s.info.tx_fifo_depth);            // many watermark refills, not one blast
  CHECK(gSe.wmLast == 0);                                 // the watermark request is dropped at the end
  CHECK(gSe.mcmd0 == (1u << 27));                         // M_CMD0: TX_ONLY, no FRAGMENTATION
  CHECK(!gSe.dmaModeEnSeen && gSe.dmaArmWrites == 0 && gSe.gsiEventNonZero == 0);
  // the wedged engine: bounded -ETIMEDOUT inside poll_limit, cancel/abort recovery, snap taken, still no DMA registers
  CHECK(mockUp(&s) == 0);
  s.poll_limit = 10;
  gSe.silent = true;
  CHECK(geni_spi_transfer(&s, wire, nullptr, 64, 0) == -110);
  CHECK(s.snap_valid == 1);
  CHECK(gSe.cancelWrites == 1 && gSe.abortWrites == 1);
  CHECK(!gSe.dmaModeEnSeen && gSe.dmaArmWrites == 0);
}

// --------------------------------------------------- 9. the GPI facts (GpiDma.h, ANALYSIS-GPI §5/§2/§7/§9)
// 1 TRE encoding: the TX burst's three TREs equal the §5 dword table exactly (word_sz 4, div 10, src 0, cmd 1, types
//   0x22/0x20/0x10, CHAIN+CHAIN+IEOT, no LINK, no BEI); the Immediate-DMA form for len <= 8.
// 2 ring math: WP advance + wrap over the 64 elements; the avail count; the doorbell LSB = ring base LSB + the WP offset.
// 3 event decode: SUCCESS/EOT complete; UNEXP_ERR errors; STALE skipped; the ptr discriminator rejects a GO-TRE ptr;
//   the packed layout matches gpi.c's __packed xfer_compl_event byte for byte.
// 4 gpii selection: mask 0x1e -> 1..4 in ascending order, the first all-zero CHSTATE pair wins; all-nonzero -> no gpii.
static void testGpiFacts()
{
  using namespace pianogpi;
  const SpiTxCfg tx;   // the defaults: word 4, div 10, src 0, cs 0, frag 0
  // 1. the §5 table, dword by dword (gpi_create_spi_tre, gpi.c:1702-1794)
  const Tre c = config0(tx), g = go(tx);
  CHECK(c.d[0] == (4u | (1u << 24) | (1u << 25)));   // WORD_SZ 4, TX_PACK, RX_PACK; no LOOPBACK/CS/CPHA/CPOL (mode 0)
  CHECK(c.d[1] == 0);
  CHECK(c.d[2] == 10u);                              // CLK_DIV 10, CLK_SRC 0
  CHECK(c.d[3] == ((typeConfig0 << 16) | treChain));
  CHECK(g.d[0] == 1u);                               // SPI_TX, FRAG 0, CS 0
  CHECK(g.d[1] == 0 && g.d[2] == 0);                 // rx_len 0
  CHECK(g.d[3] == ((typeGo << 16) | treChain));
  const uint64_t pa = 0x123456780ull;
  const Tre d = dma(pa, 16400);
  CHECK(d.d[0] == 0x23456780u && d.d[1] == 1u);      // the buffer PA, both halves
  CHECK(d.d[2] == 16400u);
  CHECK(d.d[3] == ((typeDma << 16) | treIeot));      // IEOT only on the DMA TRE (MEM_TO_DEV)
  CHECK(!(c.d[3] & (treIeot | treLink | treBei)) && !(g.d[3] & (treIeot | treLink | treBei)));
  // the split caps hold in one DMA TRE: 32 KiB << the 24-bit length bound (16 MiB - 1)
  CHECK(kMaxSegmentBytes <= dmaLen);
  // Immediate-DMA (gpi.c:1766-1777): data inline little-endian, len nibble, IEOT
  const uint8_t five[5] = {0x61, 0x62, 0x63, 0x64, 0x65};
  const Tre i = immDma(five, 5);
  CHECK(i.d[0] == 0x64636261u && i.d[1] == 0x65u);
  CHECK(i.d[2] == 5u && i.d[3] == ((typeImmDma << 16) | treIeot));
  // 2. ring math over the 64-element channel ring
  const uintptr_t base = 0x1000;
  CHECK(ringNext(base, base, kChRingBytes) == base + kElBytes);
  uintptr_t wp = base;
  for (unsigned n = 0; n < 64; ++n) wp = ringNext(wp, base, kChRingBytes);
  CHECK(wp == base);                                 // 64 advances wrap to the start
  CHECK(ringAvail(base, base, base, kChRingBytes) == 63);           // one element always reserved
  CHECK(ringAvail(base + 3 * kElBytes, base, base, kChRingBytes) == 60);
  CHECK(ringAvail(base + 63 * kElBytes, base, base, kChRingBytes) == 0);   // full (the reserved slot)
  CHECK(ringAvail(base + 2 * kElBytes, base + 4 * kElBytes, base, kChRingBytes) == 1);
  // the doorbell carries the new WP's physical address, one 32-bit store (gpi.c:717-735)
  CHECK(uint32_t(pa + 3 * kElBytes) == 0x234567b0u);   // base LSB + the WP offset, MSB latched at setup
  // 3. the event element: the packed layout must match gpi.c's __packed xfer_compl_event (ptr 0..7, length 8..10,
  //    code 11, status 12..13, type 14, chid 15)
  Event e = {};
  e.ptr = pa;
  e.length = 16400;
  e.code = tceEot;
  e.status = 0;
  e.type = evTypeXferComplete;
  e.chid = 0;
  const uint8_t *raw = reinterpret_cast<const uint8_t *>(&e);
  CHECK(raw[8] == 0x10 && raw[9] == 0x40 && raw[10] == 0);   // 16400 = 0x4010 little-endian in 24 bits
  CHECK(raw[11] == 2 && raw[12] == 0 && raw[13] == 0 && raw[14] == 0x22 && raw[15] == 0);
  CHECK(eventOk(e) && eventMatches(e, pa));
  CHECK(!eventMatches(e, pa - kElBytes));            // the GO TRE's ring address is rejected
  CHECK(!eventMatches(e, pa) == false && [&] { Event other = e; other.chid = 1; return !eventMatches(other, pa); }());
  Event err = e;
  err.code = tceUnexpErr;
  CHECK(!eventOk(err));                              // UNEXP_ERR: error, the ERROR_LOG read is the caller's move
  Event stale = e;
  stale.type = evTypeStale;
  CHECK(!eventOk(stale));                            // STALE: logged and skipped
  Event succ = e;
  succ.code = tceSuccess;
  CHECK(eventOk(succ));                              // SUCCESS and EOT both complete the burst
  // 4. the gpii selection (gpi_find_avail_gpii's shape, gpi.c:2108-2147)
  uint32_t states[16][2] = {};
  auto rd = [&](uint32_t n, uint32_t k) { return states[n][k]; };
  CHECK(gpiiFromMask(0x1e, rd) == 1);                // 1..4 masked, first all-zero pair wins
  states[1][0] = stateAllocated;
  CHECK(gpiiFromMask(0x1e, rd) == 2);
  states[2][1] = stateStarted;
  CHECK(gpiiFromMask(0x1e, rd) == 3);
  for (uint32_t n = 1; n <= 4; ++n) states[n][0] = states[n][1] = stateStarted;
  CHECK(gpiiFromMask(0x1e, rd) == ~0u);              // all-nonzero: the refusal, nothing written
  states[4][0] = states[4][1] = stateNotAllocated;
  CHECK(gpiiFromMask(0x18, rd) == 4);                // only {3,4} masked; 3 busy, 4 free
  // the register-map facts the bring-up leans on (gpi.c:71-212)
  CHECK(chCntxt0(1, 0) == 0x24000u && chCntxt0(1, 1) == 0x24080u && evCntxt0(1) == 0x25000u);
  CHECK(chDoorbell(1, 0) == 0x26000u && evDoorbell(1) == 0x26100u);
  CHECK(chCmd(1) == 0x27008u && evCmd(1) == 0x27010u && errorLog(1) == 0x27200u);
  CHECK(chScratch0(1, 0) == 0x24060u && chQos(1, 0) == 0x2405cu);
  CHECK(chCntxt0(4, 1) == 0x30080u);                 // stride 0x4000, 0x80 per chid
  CHECK(scratch0(1, 1, 7) == ((1u << 16) | (1u << 4) | 7u));
  CHECK(chCmdWord(chStart, 0) == (1u << 24) && chCmdWord(chStop, 0) == (2u << 24));
  CHECK(stateOf(0x00200000u) == stateStarted && stateOf(0) == stateNotAllocated);
  CHECK(kChRingBytes == 1024 && kEvRingBytes == 4096 && kElBytes == 16 && kBurstTres == 3 && kCmdTimeoutUs == 250000);
}

int main()
{
  testCarrier();
  testSamples();
  testBitmap();
  testSplit();
  testValidate();
  testGate();
  testModePollLimit();
  testNecGolden();
  testFifoRegisterMock();
  testGpiFacts();
  std::printf("PianoIR host tests: %d checks, %d failures\n", checks, failures);
  return failures ? 1 : 0;
}
