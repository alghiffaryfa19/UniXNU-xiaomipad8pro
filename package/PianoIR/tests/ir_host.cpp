// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host test of PianoIR's portable part (IrWave.h, IrValidate.h, PianoIrMsg.h, IrBus.h, IrEncoders.h): the carrier arithmetic,
// the us->sample rounding, the MSB-first bitmap (checked against a recomputation written here, not against IrWave's own
// helpers), the segment splitter and its caps, the user-client argument validation, the boot-argument gate and the NEC
// golden frame through IrEncoders.h (a C header with an extern "C" guard, includable from C++).
//   c++ -std=c++20 -Wall -Wextra -Werror -I.. -I../../PianoTouch -I../../PianoDwc3 -I../../include ir_host.cpp -o /tmp/ir_host && /tmp/ir_host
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

int main()
{
  testCarrier();
  testSamples();
  testBitmap();
  testSplit();
  testValidate();
  testGate();
  testNecGolden();
  std::printf("PianoIR host tests: %d checks, %d failures\n", checks, failures);
  return failures ? 1 : 0;
}
