// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host tests of PianoBluetooth's portable code:
//   GeniUart.h  what level 1 loads and when (GCC/TLMM always; the wrapper and SE6 only with all five branches running, never a FIFO
//               window; the SMMU stream scan), the decoders (RCG and DFS rates, FIFO geometry, serial clock), the clock plan for
//               115200 and 3.2 Mbit/s on both QUP generations, the UART set-up plan, FIFO word packing and the RX status decode
//   HciH4.h     the encoder and the byte-stream decoder (split packets, IBS bytes between packets, resynchronisation, oversized);
//               the LE event mask patcher (bluetoothd's own command order, split at every offset, look-alike ACL payload, switch);
//               the audio counters (the tablet's buffer reply, ACL credits per link, legacy/enhanced synchronous set-up, SCO);
//               the coalesced SCO rx splitter (bt-sco-split: 2 x rx-len -> two rx-len packets, flags copied, in order, split at
//               every offset; rx-len and any other length unchanged; the switch off the identity)
//               the synchronous packet-type override (piano-bt-scotypes: in place, split at every offset, look-alike ACL)
//               the enhanced set-up filter (piano-bt-esco-hci: identity when off, conversion and answer mapping split anywhere)
//               the wideband lane's detection (piano-bt-wbs: H2 framing facts, the wire bytes never depend on the switch,
//               CVSD untouched, mSBC transparent preserved with the host's T2 parameters, H2-framed 120 -> 2 x 60 split)
//   QcaCodec.h  the commands' bytes, the reply parsers, the file names, the NVM tag patcher and its bounds, the download plan, and
//               the whole set-up sequence against a simulated controller, with faults (no answer at the new speed, a missing board
//               NVM, no NVM at all, a hardware error during the download, a failing reset, a malformed version, a stop request)
//   c++ -std=c++20 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -I.. bt_host.cpp -o /tmp/bt_host && /tmp/bt_host
#include "BtUartRing.h"
#include "GeniUart.h"
#include "HciH4.h"
#include "QcaCodec.h"
#include "QcaSim.h"
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <deque>
#include <map>
#include <string>
#include <vector>

using namespace pianobt;
using namespace pianobt::sim;
static int failures;
#define CHECK(c) do { if (!(c)) { std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++failures; } } while (0)

// ------------------------------------------------------------------------------------------------------------ the MMIO model
struct Soc {
  std::map<uint64_t, uint32_t> regs;
  std::vector<uint64_t> loads;
  uint32_t load(uint64_t pa)
  {
    loads.push_back(pa);
    auto it = regs.find(pa);
    return it == regs.end() ? 0 : it->second;
  }
  unsigned in(uint64_t base, uint64_t bytes) const
  {
    unsigned n = 0;
    for (uint64_t pa : loads) n += pa >= base && pa < base + bytes;
    return n;
  }
  void clocks(bool on, bool ahbHwGated = false)
  {
    regs[kGcc + kGccQup2Vote] = on ? kVoteBits : 0;
    for (const Branch &b : kBranches) {
      uint32_t v = on ? 1u : kCbcrClkOff;
      if (ahbHwGated && b.hwcg) v = kCbcrClkOff | kCbcrHwCtl | 1u;
      regs[kGcc + b.cbcr] = v;
    }
  }
};
static auto loader(Soc &s)
{
  return [&s](uint64_t pa) { return s.load(pa); };
}

static void testSurveyGates()
{
  Soc s;
  s.clocks(false);
  Clocks c = surveyClocks(loader(s), false);
  CHECK(!c.seOn);
  Pins p = surveyPins(loader(s));
  Se se = surveySe(c, true, loader(s));
  CHECK(!se.read);
  CHECK(s.in(kSe6, kSe6Bytes) == 0);
  CHECK(s.in(kQup2, kQup2Bytes) == 0);
  CHECK(s.in(kTlmm, 0x200000) == 2 * kPinCount);
  for (uint64_t pa : s.loads) CHECK((pa >= kGcc && pa < kGcc + 0x100000) || (pa >= kTlmm && pa < kTlmm + 0x200000));
  (void)p;

  // Hardware-gated AHB branches: not running by default, running with the hwcg rule (their vote bits are set).
  s.loads.clear();
  s.clocks(true, true);
  c = surveyClocks(loader(s), false);
  CHECK(!c.on[kBrMAhb] && !c.on[kBrSAhb] && c.on[kBrS6] && !c.seOn);
  c = surveyClocks(loader(s), true);
  CHECK(c.on[kBrMAhb] && c.on[kBrSAhb] && c.seOn);
  s.regs[kGcc + kGccQup2Vote] = kVoteBits & ~kVoteMAhb;   // not voted: hardware gating alone does not count
  c = surveyClocks(loader(s), true);
  CHECK(!c.on[kBrMAhb] && !c.seOn);

  // All on: the SE is read, the FIFO windows never.
  s.loads.clear();
  s.clocks(true);
  s.regs[kQup2 + kQupHwVersion] = 0x30090000;
  s.regs[kSe6 + kFwRevision] = 0x0204;
  s.regs[kSe6 + kHwParam0] = 0x20100000;   // 32-bit words, depth 16
  c = surveyClocks(loader(s), false);
  CHECK(c.seOn);
  se = surveySe(c, true, loader(s));
  CHECK(se.read);
  CHECK(decodeFwRevision(se.fwRevision).protocol == kProtoUart && decodeFwRevision(se.fwRevision).version == 4);
  CHECK(s.in(kSe6 + kTxFifo, kTxFifoStatus - kTxFifo) == 0);
  CHECK(s.in(kQup2, kQup2Bytes) == 1);
  for (uint32_t off : kSeSurveyOffsets) CHECK(!inFifoWindow(off));
  // Not wanted (piano-bt-se=0): nothing of the SE.
  s.loads.clear();
  se = surveySe(c, false, loader(s));
  CHECK(!se.read && s.in(kSe6, kSe6Bytes) == 0);
}

static void testDecoders()
{
  // 7.3728 MHz: GPLL0 even (300 MHz) x 384 / 15625, half divider field 1 (divide by 1), dual-edge M/N mode.
  const uint32_t cfg = (6u << 8) | (2u << 12) | 1u, m = 384, n = ~(15625u - 384u);
  CHECK(rcgRate(cfg, m, n) == 7372800);
  CHECK(rcgRate((6u << 8) | (2u << 12) | 1u, 64, ~(375u - 64u)) == 51200000);
  CHECK(rcgRate(0, 0, 0) == 19200000);                         // TCXO, no divider
  CHECK(rcgRate((1u << 8) | 11u, 0, 0) == 100000000);          // GPLL0 / 6 (field 2 x 6 - 1)
  CHECK(rcgRate(2u << 8, 0, 0) == 0);                          // GPLL7: unknown rate
  CHECK(rcgRate((6u << 8) | (2u << 12), 0, 0) == 0);           // M/N mode with M = 0
  // DFS: levels read only when enabled.
  Soc s;
  s.clocks(false);
  const uint64_t r = kGcc + kGccS6Rcg;
  s.regs[r + kRcgDfsCmd] = 1u | (3u << 1);
  s.regs[r + kRcgDfsPerf + 0] = cfg;
  s.regs[r + kRcgDfsM + 0] = m;
  s.regs[r + kRcgDfsN + 0] = n;
  s.regs[r + kRcgDfsPerf + 4] = (6u << 8) | (2u << 12) | 1u;
  s.regs[r + kRcgDfsM + 4] = 64;
  s.regs[r + kRcgDfsN + 4] = ~(375u - 64u);
  Clocks c = surveyClocks(loader(s), false);
  CHECK(c.dfs && c.dfsLevel == 3 && c.dfsHz[0] == 7372800 && c.dfsHz[1] == 51200000);
  uint32_t levels[16];
  CHECK(clockLevels(c, levels, 16) == 8);                      // levels 2..7 are TCXO (all-zero registers): 19.2 MHz
  s.regs[r + kRcgDfsCmd] = 0;
  s.loads.clear();
  c = surveyClocks(loader(s), false);
  CHECK(!c.dfs && s.in(r + kRcgDfsPerf, 0x80) == 0);
  CHECK(clockLevels(c, levels, 16) == 16 && levels[0] == 7372800 && levels[6] == 51200000);
  // FIFO geometry: the 6-bit depth before QUP 3.10, the 8-bit one from it on.
  CHECK(decodeFifo(0x20400000, 0x30090000).depth == 0 && decodeFifo(0x20400000, 0x300a0000).depth == 64);
  CHECK(decodeFifo(0x20100000, 0x20050000).depth == 16 && decodeFifo(0x20100000, 0x20050000).widthBits == 32);
  CHECK(decodeSerClk(1u | (4u << 4)).enabled && decodeSerClk(1u | (4u << 4)).divider == 4);
  CHECK(sampling(0x20050000) == 16 && sampling(0x20040000) == 32);
  Se se;
  se.qupVersion = 0x30090000;
  se.mClk = 1u | (4u << 4);
  CHECK(seBaud(se, 7372800) == 115200);
  // Pins: the DT's states.
  CHECK(pinAsDt(kPins[kPinTx], decodePin((1u << 2) | 3u, 0)));
  CHECK(!pinAsDt(kPins[kPinTx], decodePin(0, 0)));
  CHECK(pinAsDt(kPins[kPinWlanEn], decodePin(0x201, 0)));
}

static void testSmmu()
{
  Soc s;
  s.regs[kSmmu + 0x20] = 4;            // 4 stream-match groups
  s.regs[kSmmu + 0x24] = 0x60000053;   // 83 banks, 128 pages
  auto rd = [&](uint32_t off) { return s.load(kSmmu + off); };
  SmmuStream m = surveySmmu(kStreamQup2, rd);
  CHECK(!m.error && m.count == 0 && m.banks == 83 && m.pages == 128);
  s.regs[kSmmu + 0x800 + 4] = 0x80000000u | kStreamQup2;
  s.regs[kSmmu + 0xc00 + 4] = 1u << 16;   // bypass
  s.regs[kSmmu + 0x800 + 8] = 0x80000000u | (0x3u << 16) | 0x420;   // a masked group covering 0x420..0x423
  s.regs[kSmmu + 0xc00 + 8] = 5;          // translate through bank 5
  s.regs[kSmmu + (128 + 5) * 4096] = 1;   // its SCTLR: translation on
  m = surveySmmu(kStreamQup2, rd);
  CHECK(m.count == 2 && m.found[0].group == 1 && ((m.found[0].s2cr >> 16) & 3) == 1);
  CHECK(m.found[1].group == 2 && m.found[1].sctlr == 1);
  s.regs[kSmmu + 0x24] = 0x80000053;      // unsupported geometry
  CHECK(surveySmmu(kStreamQup2, rd).error != nullptr);
}

static void testClockPlan()
{
  const ClockPlan a = planClock(115200, 0x30090000, kS6Rates, kS6RateCount);
  CHECK(a.ok && a.sampling == 16 && a.sourceHz == 7372800 && a.divider == 4 && a.baud == 115200 && a.errorPpm == 0);
  CHECK(a.serClkCfg == (1u | (4u << 4)) && a.level == 0);
  const ClockPlan b = planClock(3200000, 0x30090000, kS6Rates, kS6RateCount);
  CHECK(b.ok && b.sourceHz == 51200000 && b.divider == 1 && b.baud == 3200000 && b.level == 6);
  const ClockPlan c = planClock(115200, 0x20040000, kS6Rates, kS6RateCount);   // an older QUP: 32 samples a bit
  CHECK(c.ok && c.sampling == 32 && c.sourceHz == 7372800 && c.divider == 2);
  const ClockPlan d = planClock(3200000, 0x20040000, kS6Rates, kS6RateCount);
  CHECK(d.ok && d.sourceHz == 102400000 && d.divider == 1);
  const uint32_t fast[1] = {128000000};
  CHECK(!planClock(300, 0x30090000, fast, 1).ok);   // 128 MHz / 4800 Hz needs a divider above 4095
  CHECK(!planClock(115200, 0x30090000, fast, 0).ok);
  const ClockPlan e = planClock(1000000, 0x30090000, kS6Rates, kS6RateCount);
  CHECK(e.ok && e.baud == 1000000 && e.errorPpm == 0);
}

static void testUartPlan()
{
  const Packing k = uartPacking();
  CHECK(k.cfg0 == 0x4380e && k.cfg1 == 0xc3e0e && k.byteGran == 0);
  UartOptions o;
  UartPlan p = planUart(o, 0x30090000, 16, kS6Rates, kS6RateCount);
  CHECK(p.ok && p.count > 20);
  auto value = [&](uint32_t off) -> long long {
    for (unsigned i = 0; i < p.count; ++i)
      if (p.writes[i].offset == off) return p.writes[i].value;
    return -1;
  };
  for (unsigned i = 0; i < p.count; ++i) CHECK(!inFifoWindow(p.writes[i].offset));
  CHECK(value(kUartTxTransCfg) == 0 && value(kUartManualRfr) == -1 && value(kRxRfrWatermark) == 14);
  CHECK(value(kSerMClkCfg) == (1 | (4 << 4)) && value(kClkSel) == 0 && value(kSeIrqEn) == 0 && value(kDmaModeEn) == 0);
  CHECK(value(kUartTxWordLen) == 8 && value(kUartTxStopBits) == 0 && value(kUartLoopback) == 0 && value(kUartRxStale) == 160);
  CHECK(planOrs(kCgcCtrl) && planOrs(kMIrqEn) && !planOrs(kUartTxTransCfg));
  o.hwFlow = false;
  o.loopback = true;
  o.baud = 3200000;
  p = planUart(o, 0x30090000, 16, kS6Rates, kS6RateCount);
  CHECK(p.ok && value(kUartTxTransCfg) == kUartCtsMask && value(kUartLoopback) == 3 && value(kClkSel) == 6);
  CHECK(!planUart(o, 0x30090000, 2, kS6Rates, kS6RateCount).ok);
  // FIFO words and the RX status.
  const uint8_t bytes[5] = {0x04, 0x0e, 0x04, 0x01, 0x99};
  CHECK(packWord(bytes, 4) == 0x01040e04 && packWord(bytes + 4, 1) == 0x99);
  uint8_t back[4] = {};
  CHECK(unpackWord(0x01040e04, back, 4) == 4 && back[0] == 0x04 && back[3] == 0x01);
  RxStatus rs = decodeRxStatus(kRxLast | (2u << kRxLastValidShift) | 3);
  CHECK(rs.words == 3 && rs.last && rs.lastBytes == 2 && rxBytes(rs) == 10);
  rs = decodeRxStatus(kRxLast | 2);
  CHECK(rs.lastBytes == 4 && rxBytes(rs) == 8);
  CHECK(rxBytes(decodeRxStatus(5)) == 20 && rxBytes(decodeRxStatus(0)) == 0);
}

// -------------------------------------------------------------------------------------------------------------- H4
struct Seen {
  std::vector<std::pair<uint8_t, std::vector<uint8_t>>> packets;
  std::vector<uint8_t> ibs;
};
static auto sinkFor(Seen &seen)
{
  return [&seen](uint8_t type, const uint8_t *p, size_t n) {
    if (!p) seen.ibs.push_back(type);
    else seen.packets.push_back({type, std::vector<uint8_t>(p, p + n)});
  };
}

static void testH4()
{
  uint8_t f[16];
  const uint8_t sub = 0x19;
  CHECK(h4Command(f, sizeof f, 0xfc00, &sub, 1) == 5 && f[0] == 1 && f[1] == 0x00 && f[2] == 0xfc && f[3] == 1 && f[4] == 0x19);
  CHECK(h4Command(f, 4, 0xfc00, &sub, 1) == 0);
  const uint8_t d[3] = {1, 2, 3};
  CHECK(h4Acl(f, sizeof f, 0x002a, 2, d, 3) == 8 && f[1] == 0x2a && f[2] == 0x20 && f[3] == 3 && f[4] == 0);
  CHECK(h4Acl(f, sizeof f, 0xf00, 0, d, 3) == 0);

  H4Decoder dec;
  Seen seen;
  // A Command Complete split in three, an IBS sleep between packets, a junk byte, an ACL packet, a zero-length event.
  const uint8_t a[] = {0x04, 0x0e, 0x04};
  const uint8_t b[] = {0x01, 0x03, 0x0c};
  const uint8_t c[] = {0x00, 0xfe, 0x77, 0x02, 0x2a, 0x20, 0x02, 0x00, 0xaa, 0xbb, 0x04, 0xff, 0x00, 0xfd};
  dec.feed(a, sizeof a, sinkFor(seen));
  CHECK(seen.packets.empty() && !dec.idle());
  dec.feed(b, sizeof b, sinkFor(seen));
  dec.feed(c, sizeof c, sinkFor(seen));
  CHECK(seen.packets.size() == 3 && dec.idle());
  CHECK(seen.packets[0].first == kH4Event && seen.packets[0].second.size() == 6 && seen.packets[0].second[0] == 0x0e);
  CommandComplete cc;
  CHECK(parseCommandComplete(seen.packets[0].second.data(), 6, cc) && cc.opcode == 0x0c03 && cc.retLen == 1 && cc.ret[0] == 0);
  CHECK(seen.packets[1].first == kH4Acl && seen.packets[1].second.size() == 6);
  CHECK(seen.packets[2].first == kH4Event && seen.packets[2].second.size() == 2);
  CHECK(seen.ibs.size() == 2 && seen.ibs[0] == kIbsSleepInd && seen.ibs[1] == kIbsWakeInd);
  CHECK(dec.stats().resyncs == 1 && dec.stats().packets == 3 && dec.stats().ibs == 2);
  // An ACL packet longer than the buffer is skipped whole; the next packet decodes.
  std::vector<uint8_t> big = {0x02, 0x01, 0x00, 0x00, 0x08};   // 2048 bytes
  big.resize(big.size() + 2048, 0x55);
  big.insert(big.end(), {0x04, 0x10, 0x01, 0x42});
  seen = {};
  dec.feed(big.data(), big.size(), sinkFor(seen));
  CHECK(dec.stats().oversized == 1 && seen.packets.size() == 1 && seen.packets[0].second[0] == kEvHardwareError);
  CommandStatus cs;
  const uint8_t st[6] = {0x0f, 0x04, 0x0c, 0x01, 0x48, 0xfc};
  CHECK(parseCommandStatus(st, 6, cs) && cs.status == 0x0c && cs.opcode == 0xfc48);
  const uint8_t bad[5] = {0x0e, 0x04, 0x01, 0x03, 0x0c};
  CHECK(!parseCommandComplete(bad, 5, cc));   // its length byte says 4 parameters, only 3 are there
}

static void testH4LengthLimits()
{
  const std::vector<std::vector<uint8_t>> frames = {
    {kH4Command, 0x03, 0x0c, 255},
    {kH4Event, kEvVendor, 255},
    {kH4Acl, 1, 0x20, 0, 4},
    {kH4Acl, 1, 0x20, 1, 4},
    {kH4Acl, 1, 0x20, 0xff, 0xff},
  };
  const size_t payloads[] = {255, 255, 1024, 1025, 65535};
  const uint8_t next[] = {kH4Event, kEvVendor, 0};
  for (size_t i = 0; i < frames.size(); ++i) {
    auto frame = frames[i];
    frame.resize(frame.size() + payloads[i], kIbsWakeInd);
    H4Decoder decoder;
    Seen seen;
    decoder.feed(frame.data(), frame.size() - 1, sinkFor(seen));
    CHECK(!decoder.idle() && seen.packets.empty() && seen.ibs.empty());
    decoder.feed(frame.data() + frame.size() - 1, 1, sinkFor(seen));
    const bool fits = frame.size() - 1 <= H4Decoder::kMax;
    CHECK(decoder.idle() && decoder.stats().oversized == unsigned(!fits));
    CHECK(seen.packets.size() == size_t(fits) && seen.ibs.empty());
    if (fits && !seen.packets.empty())
      CHECK(seen.packets.front().first == frame[0] &&
            seen.packets.front().second == std::vector<uint8_t>(frame.begin() + 1, frame.end()));
    decoder.feed(next, sizeof next, sinkFor(seen));
    CHECK(decoder.idle() && seen.packets.size() == size_t(fits) + 1);

    // Losing a transport mid-header or mid-payload discards the partial frame.
    for (size_t cut : {size_t(1), frames[i].size() - 1, frame.size() - 1}) {
      seen = {};
      decoder.feed(frame.data(), cut, sinkFor(seen));
      CHECK(!decoder.idle() && seen.packets.empty());
      decoder.reset();
      decoder.feed(next, sizeof next, sinkFor(seen));
      CHECK(decoder.idle() && seen.packets.size() == 1);
    }
  }
  const uint8_t badComplete[] = {kEvCommandComplete, 2, 1, 0};
  const uint8_t badStatus[] = {kEvCommandStatus, 3, 0, 1, 3, 0};
  CommandComplete complete;
  CommandStatus status;
  CHECK(!parseCommandComplete(badComplete, sizeof badComplete, complete));
  CHECK(!parseCommandStatus(badStatus, sizeof badStatus, status));
}

static void testUartRing()
{
  std::vector<uint8_t> ring(BT_TTY_FIFO), in(BT_TTY_FIFO), out(BT_TTY_FIFO);
  for (size_t i = 0; i < in.size(); ++i) in[i] = uint8_t(i ^ (i >> 8));
  uint32_t head = BT_TTY_FIFO - 2, len = 0;
  bt_tty_fifo_put(ring.data(), head, &len, nullptr, 0);
  bt_tty_fifo_get(ring.data(), &head, &len, nullptr, 0);
  CHECK(head == BT_TTY_FIFO - 2 && len == 0);
  bt_tty_fifo_put(ring.data(), head, &len, in.data(), BT_TTY_FIFO);
  CHECK(len == BT_TTY_FIFO && ring[BT_TTY_FIFO - 2] == in[0] && ring[0] == in[2]);
  uint8_t prefix[3] = {};
  bt_tty_fifo_get(ring.data(), &head, &len, prefix, sizeof prefix);
  CHECK(head == 1 && len == BT_TTY_FIFO - sizeof prefix && !memcmp(prefix, in.data(), sizeof prefix));
  bt_tty_fifo_put(ring.data(), head, &len, prefix, sizeof prefix);
  CHECK(len == BT_TTY_FIFO);
  bt_tty_fifo_get(ring.data(), &head, &len, out.data(), BT_TTY_FIFO);
  CHECK(head == 1 && len == 0 && !memcmp(out.data(), in.data() + sizeof prefix, BT_TTY_FIFO - sizeof prefix) &&
        !memcmp(out.data() + BT_TTY_FIFO - sizeof prefix, prefix, sizeof prefix));
}

// ------------------------------------------------------------------------------------------------------------ LE event mask patch
static std::vector<uint8_t> leMaskStream()
{
  // bluetoothd's own order on 11-20 (pklg): Set Event Mask 0x0c01 (also 8 bytes), Page 2, LE Set Event Mask 0x101f, an ACL packet
  // whose payload looks like an LE Set Event Mask, an IBS byte, the sleep mask 0x61a7b (bits already there), a mask without LE
  // Connection Complete, an LE Set Event Mask with a wrong length (left alone), a 300-byte ACL packet, a SCO and an ISO packet.
  std::vector<uint8_t> s = {0x01, 0x01, 0x0c, 0x08, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x3f,
                            0x01, 0x63, 0x0c, 0x08, 0x00, 0x00, 0x00, 0x02, 0x00, 0x00, 0x00, 0x00,
                            0x01, 0x01, 0x20, 0x08, 0x1f, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
                            0x02, 0x40, 0x00, 0x0c, 0x00, 0x01, 0x01, 0x20, 0x08, 0x1f, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
                            0xfd,
                            0x01, 0x01, 0x20, 0x08, 0x7b, 0x1a, 0x06, 0x00, 0x00, 0x00, 0x00, 0x00,
                            0x01, 0x01, 0x20, 0x08, 0x02, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
                            0x01, 0x01, 0x20, 0x07, 0x1f, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00,
                            0x02, 0x41, 0x20, 0x2c, 0x01};
  for (unsigned i = 0; i < 300; ++i) s.push_back(i % 7 ? 0x01 : 0x20);
  const uint8_t tail[] = {0x03, 0x05, 0x00, 0x02, 0xaa, 0xbb, 0x05, 0x01, 0x00, 0x02, 0x00, 0x01, 0x01,
                          0x01, 0x01, 0x20, 0x08, 0x1f, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00};
  s.insert(s.end(), tail, tail + sizeof tail);
  return s;
}

static void testLeMask()
{
  const std::vector<uint8_t> in = leMaskStream();
  // Disabled: nothing changes; every LE Set Event Mask with 8 bytes is still reported (four of them).
  {
    H4LeMaskPatcher p;
    std::vector<uint8_t> s = in;
    std::vector<H4LeMaskPatcher::Seen> seen;
    p.patch(s.data(), s.size(), false, [&](const H4LeMaskPatcher::Seen &x) { seen.push_back(x); });
    CHECK(s == in && seen.size() == 4 && p.stats().masks == 4 && p.stats().patched == 0 && p.stats().resyncs == 0);
    CHECK(seen.size() == 4 && seen[0].from == 0x101f && seen[0].to == 0x101f && seen[1].from == 0x061a7b);
  }
  // Enabled, whole and split at every offset: 0x101f -> 0x185f (twice), 0x61a7b and 0x1002 unchanged, no other byte touched.
  for (size_t cut = 0; cut <= in.size(); ++cut) {
    H4LeMaskPatcher p;
    std::vector<uint8_t> s = in;
    std::vector<H4LeMaskPatcher::Seen> seen;
    auto sink = [&](const H4LeMaskPatcher::Seen &x) { seen.push_back(x); };
    p.patch(s.data(), cut, true, sink);
    p.patch(s.data() + cut, s.size() - cut, true, sink);
    std::vector<size_t> diff;
    for (size_t i = 0; i < s.size(); ++i)
      if (s[i] != in[i]) diff.push_back(i);
    const size_t first = 28, last = in.size() - 8;   // the two 0x101f masks' first parameter bytes
    const bool ok = diff.size() == 4 && diff[0] == first && diff[1] == first + 1 && diff[2] == last && diff[3] == last + 1 &&
                    s[first] == 0x5f && s[first + 1] == 0x18 && s[last] == 0x5f && s[last + 1] == 0x18;
    const bool reports = seen.size() == 4 && seen[0].from == 0x101f && seen[0].to == 0x185f && seen[1].from == seen[1].to &&
                         seen[1].to == 0x061a7b && seen[2].from == 0x1002 && seen[2].to == 0x1002 && seen[3].from == 0x101f && seen[3].to == 0x185f;
    if (!ok || !reports || p.stats().patched != 2) {
      std::printf("FAIL le mask split at %zu: %zu diff(s)\n", cut, diff.size());
      ++failures;
      break;
    }
  }
  // Byte by byte, enabled: the same result.
  {
    H4LeMaskPatcher p;
    std::vector<uint8_t> s = in;
    unsigned reports = 0;
    for (size_t i = 0; i < s.size(); ++i) p.patch(s.data() + i, 1, true, [&](const H4LeMaskPatcher::Seen &) { ++reports; });
    CHECK(reports == 4 && p.stats().patched == 2 && s[28] == 0x5f && s[29] == 0x18);
  }
  // A switch between two commands takes effect at the next mask; one inside a command does not split it.
  {
    H4LeMaskPatcher p;
    uint8_t a[] = {0x01, 0x01, 0x20, 0x08, 0x1f, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00};
    p.patch(a, 6, false, [](const H4LeMaskPatcher::Seen &) {});
    p.patch(a + 6, sizeof a - 6, true, [](const H4LeMaskPatcher::Seen &) {});
    CHECK(a[4] == 0x1f && a[5] == 0x10);
    uint8_t b[] = {0x01, 0x01, 0x20, 0x08, 0x1f, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00};
    p.patch(b, sizeof b, true, [](const H4LeMaskPatcher::Seen &) {});
    CHECK(b[4] == 0x5f && b[5] == 0x18 && p.stats().patched == 1);
  }
  // A junk byte between packets is counted and passed on; framing resumes at the next indicator.
  {
    H4LeMaskPatcher p;
    uint8_t c[] = {0x99, 0x01, 0x01, 0x20, 0x08, 0x1f, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00};
    p.patch(c, sizeof c, true, [](const H4LeMaskPatcher::Seen &) {});
    CHECK(c[0] == 0x99 && c[5] == 0x5f && c[6] == 0x18 && p.stats().resyncs == 1);
  }
  // After a transport reset a truncated ACL or mask must give way to the first new command.
  const std::vector<uint8_t> mask = {kH4Command, 1, 0x20, 8, 1, 0, 0, 0, 0, 0, 0, 0x80};
  const std::vector<uint8_t> acl = {kH4Acl, 1, 0x20, 0xff, 0xff};
  for (const auto *frame : {&mask, &acl}) {
    for (size_t cut = 1; cut < frame->size(); ++cut) {
      H4LeMaskPatcher p;
      auto partial = *frame;
      auto next = mask;
      p.patch(partial.data(), cut, true, [](const H4LeMaskPatcher::Seen &) {});
      CHECK(p.stats().masks == 0);
      p.reset();
      p.patch(next.data(), next.size(), true, [](const H4LeMaskPatcher::Seen &seen) {
        CHECK(seen.from == 0x8000000000000001ull && seen.to == 0x8000000000000841ull);
      });
      CHECK(p.stats().masks == 1 && p.stats().patched == 1 && next[4] == 0x41 && next[5] == 0x08 && next.back() == 0x80);
    }
  }
}

// ------------------------------------------------------------------------------------------------------------ LE link-ready assist
static void testLeReady()
{
  // Packets without the H4 indicator, as the decoders hand them over. The 11-20 owner device: LE Connection Complete handle 1, remote
  // features 21 00 .. (encryption + data length extension, no 2M).
  const uint8_t conn[] = {0x3e, 0x13, 0x01, 0x00, 0x01, 0x00, 0x00, 0x00, 1, 2, 3, 4, 5, 6, 0x18, 0x00, 0x00, 0x00, 0x48, 0x00, 0x00};
  const uint8_t feat[] = {0x3e, 0x0c, 0x04, 0x00, 0x01, 0x00, 0x21, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00};
  const uint8_t feat2m[] = {0x3e, 0x0c, 0x04, 0x00, 0x01, 0x00, 0x21, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00};
  const uint8_t featBad[] = {0x3e, 0x0c, 0x04, 0x1a, 0x01, 0x00, 0x21, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00};
  const uint8_t dlc[] = {0x3e, 0x0b, 0x07, 0x01, 0x00, 0xfb, 0x00, 0x48, 0x08, 0xfb, 0x00, 0x48, 0x08};
  const uint8_t phy[] = {0x3e, 0x06, 0x0c, 0x00, 0x01, 0x00, 0x02, 0x02};
  const uint8_t disc[] = {0x05, 0x04, 0x00, 0x01, 0x00, 0x08};
  const uint8_t mtuReq[] = {0x01, 0x00, 0x07, 0x00, 0x03, 0x00, 0x04, 0x00, 0x02, 0xf7, 0x00};
  const uint8_t mtuRsp[] = {0x01, 0x00, 0x07, 0x00, 0x03, 0x00, 0x04, 0x00, 0x03, 0xf7, 0x00};
  const uint8_t smpReq[] = {0x01, 0x00, 0x0b, 0x00, 0x07, 0x00, 0x06, 0x00, 0x01, 0x04, 0x00, 0x2d, 0x10, 0x0f, 0x0f};
  const uint8_t smpRsp[] = {0x01, 0x00, 0x0b, 0x00, 0x07, 0x00, 0x06, 0x00, 0x02, 0x04, 0x00, 0x2d, 0x10, 0x0f, 0x0f};
  const uint8_t contFrag[] = {0x01, 0x10, 0x07, 0x00, 0x03, 0x00, 0x04, 0x00, 0x02, 0xf7, 0x00};
  const uint8_t wantLength[] = {0x04, 0x3e, 0x0b, 0x07, 0x01, 0x00, 0x1b, 0x00, 0x48, 0x01, 0x1b, 0x00, 0x48, 0x01};
  const uint8_t wantPhy[] = {0x04, 0x3e, 0x06, 0x0c, 0x00, 0x01, 0x00, 0x01, 0x01};
  auto run = [](LeReadyAssist &a, uint64_t from, uint64_t to, bool on, std::vector<LeReadyAssist::Inject> &out) {
    for (uint64_t t = from; t <= to; t += 10) {
      LeReadyAssist::Inject i;
      while (a.due(t, on, i)) out.push_back(i);
    }
  };
  // The owner's case: no length change from anyone, no GATT: Data Length Change at +0.75 s and again at +2.25 s; no PHY (no 2M).
  {
    LeReadyAssist a;
    a.onEvent(conn, sizeof conn, 1000);
    a.onEvent(feat, sizeof feat, 1100);
    std::vector<LeReadyAssist::Inject> got;
    run(a, 1100, 9000, true, got);
    CHECK(got.size() == 2 && got[0].step == 1 && got[1].step == 3 && got[0].kind == LeReadyAssist::kInjectLength);
    CHECK(got.size() == 2 && got[0].len == sizeof wantLength && !memcmp(got[0].bytes, wantLength, sizeof wantLength) &&
          !memcmp(got[1].bytes, wantLength, sizeof wantLength));
    CHECK(a.stats().links == 1 && a.stats().features == 1 && a.stats().injectedLength == 2 && a.stats().injectedPhy == 0);
    // Each injected event is a well-formed H4 event for the host's decoder.
    H4Decoder d;
    unsigned events = 0;
    d.feed(got[0].bytes, got[0].len, [&](uint8_t type, const uint8_t *pk, size_t n) { events += pk && type == kH4Event && n == 13; });
    CHECK(events == 1 && d.idle());
  }
  // The first step is not early: nothing before +0.75 s.
  {
    LeReadyAssist a;
    a.onEvent(conn, sizeof conn, 0);
    a.onEvent(feat, sizeof feat, 5000);
    std::vector<LeReadyAssist::Inject> got;
    run(a, 5000, 5740, true, got);
    CHECK(got.empty());
    run(a, 5750, 5750, true, got);
    CHECK(got.size() == 1);
  }
  // A real length change (here before the features, as bluetoothd also accepts) cancels every length injection.
  {
    LeReadyAssist a;
    a.onEvent(conn, sizeof conn, 0);
    a.onEvent(dlc, sizeof dlc, 50);
    a.onEvent(feat, sizeof feat, 100);
    std::vector<LeReadyAssist::Inject> got;
    run(a, 100, 9000, true, got);
    CHECK(got.empty() && a.stats().realLength == 1);
  }
  // A 2M peer whose length change came but whose PHY procedure did not: one PHY Update Complete at +1.5 s, 1M both ways.
  {
    LeReadyAssist a;
    a.onEvent(conn, sizeof conn, 0);
    a.onEvent(feat2m, sizeof feat2m, 100);
    a.onEvent(dlc, sizeof dlc, 150);
    std::vector<LeReadyAssist::Inject> got;
    run(a, 100, 9000, true, got);
    CHECK(got.size() == 1 && got[0].kind == LeReadyAssist::kInjectPhy && got[0].step == 2 && got[0].len == sizeof wantPhy &&
          !memcmp(got[0].bytes, wantPhy, sizeof wantPhy));
    // With the real PHY update too, nothing.
    LeReadyAssist b;
    b.onEvent(conn, sizeof conn, 0);
    b.onEvent(feat2m, sizeof feat2m, 100);
    b.onEvent(phy, sizeof phy, 120);
    b.onEvent(dlc, sizeof dlc, 150);
    got.clear();
    run(b, 100, 9000, true, got);
    CHECK(got.empty() && b.stats().realPhy == 1);
  }
  // The host started GATT (an Exchange MTU request) or SMP (a Pairing Request): the link is ready, nothing is injected. Responses,
  // a continuing fragment and another handle do not count.
  {
    LeReadyAssist a;
    a.onEvent(conn, sizeof conn, 0);
    a.onEvent(feat, sizeof feat, 100);
    a.onHostAcl(mtuRsp, sizeof mtuRsp);
    a.onHostAcl(smpRsp, sizeof smpRsp);
    a.onHostAcl(contFrag, sizeof contFrag);
    a.onHostAcl(mtuReq, sizeof mtuReq - 1);   // ACL payload shorter than the header says
    uint8_t badL2cap[] = {1, 0, 5, 0, 0, 0, 4, 0, 0x02};
    a.onHostAcl(badL2cap, sizeof badL2cap);   // L2CAP header declares no data
    CHECK(a.stats().hostStarted == 0);
    a.onHostAcl(mtuReq, sizeof mtuReq);
    std::vector<LeReadyAssist::Inject> got;
    run(a, 100, 9000, true, got);
    CHECK(got.empty() && a.stats().hostStarted == 1);
    LeReadyAssist b;
    b.onEvent(conn, sizeof conn, 0);
    b.onEvent(feat, sizeof feat, 100);
    b.onHostAcl(smpReq, sizeof smpReq);
    got.clear();
    run(b, 100, 9000, true, got);
    CHECK(got.empty() && b.stats().hostStarted == 1);
    // GATT after the first injection stops the third step.
    LeReadyAssist c;
    c.onEvent(conn, sizeof conn, 0);
    c.onEvent(feat, sizeof feat, 100);
    got.clear();
    run(c, 100, 900, true, got);
    c.onHostAcl(mtuReq, sizeof mtuReq);
    run(c, 900, 9000, true, got);
    CHECK(got.size() == 1 && got[0].step == 1);
  }
  // Off: nothing, and no step is used up; switched on later, the due steps follow one per call.
  {
    LeReadyAssist a;
    a.onEvent(conn, sizeof conn, 0);
    a.onEvent(feat, sizeof feat, 100);
    std::vector<LeReadyAssist::Inject> got;
    run(a, 100, 9000, false, got);
    CHECK(got.empty());
    LeReadyAssist::Inject i;
    CHECK(a.due(9000, true, i) && i.step == 1);
    CHECK(a.due(9000, true, i) && i.step == 3);   // step 2 has nothing to do (no 2M) and is passed over
    CHECK(!a.due(9000, true, i));
  }
  // Failed remote features, an unknown handle, a disconnection and a reconnection on the same handle.
  {
    LeReadyAssist a;
    a.onEvent(conn, sizeof conn, 0);
    a.onEvent(featBad, sizeof featBad, 100);
    std::vector<LeReadyAssist::Inject> got;
    run(a, 100, 9000, true, got);
    CHECK(got.empty() && a.stats().features == 0);
    a.onEvent(disc, sizeof disc, 9000);
    a.onEvent(feat, sizeof feat, 9100);   // no link: ignored
    run(a, 9100, 20000, true, got);
    CHECK(got.empty() && a.stats().disconnects == 1);
    a.onEvent(conn, sizeof conn, 20000);
    a.onEvent(feat, sizeof feat, 20100);
    a.onEvent(disc, sizeof disc, 20200);   // gone before the first step
    run(a, 20100, 30000, true, got);
    CHECK(got.empty() && a.stats().links == 2);
  }
  // Eight links fit, the ninth is counted; malformed lengths are ignored.
  {
    LeReadyAssist a;
    for (uint8_t h = 1; h <= 9; ++h) {
      uint8_t c[sizeof conn];
      memcpy(c, conn, sizeof conn);
      c[4] = h;
      a.onEvent(c, sizeof c, 0);
    }
    CHECK(a.stats().links == 8 && a.stats().full == 1);
    const uint8_t shortFeat[] = {0x3e, 0x05, 0x04, 0x00, 0x01, 0x00, 0x21};
    a.onEvent(shortFeat, sizeof shortFeat, 10);
    const uint8_t lying[] = {0x3e, 0x20, 0x04, 0x00, 0x01, 0x00, 0x21, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00};
    a.onEvent(lying, sizeof lying, 10);
    CHECK(a.stats().features == 0);
  }
}

// ------------------------------------------------------------------------------------------------------------ QCA codec
static void testCodec()
{
  CHECK(baudCode(115200) == 0 && baudCode(3200000) == 0x11 && baudCode(3500000) == 0x12 && baudCode(12345) == -1);
  uint8_t f[300];
  CHECK(cmdEdl(f, sizeof f, kEdlVersion) == 5 && f[4] == 0x19);
  CHECK(cmdSetBaud(f, sizeof f, 0x11) == 5 && f[1] == 0x48 && f[2] == 0xfc && f[4] == 0x11);
  CHECK(cmdSetBaud(f, sizeof f, 0x12) == 0);   // above 3.2 Mbit/s: refused, as Linux does
  CHECK(periBaudFrame(f, sizeof f, 0x11) == 7 && f[0] == 0x31 && f[2] == 0xf1 && f[3] == 0xff && f[6] == 0x11);
  CHECK(cmdDisableLogging(f, sizeof f) == 6 && f[1] == 0x17 && f[2] == 0xfc && f[3] == 2 && f[4] == 0x14 && f[5] == 0);
  uint8_t seg[243];
  for (unsigned i = 0; i < 243; ++i) seg[i] = uint8_t(i);
  CHECK(cmdSegment(f, sizeof f, seg, 243) == 249 && f[3] == 245 && f[4] == 0x1e && f[5] == 243 && f[6] == 0 && f[248] == 242);
  CHECK(cmdSegment(f, sizeof f, seg, 0) == 0 && cmdSegment(f, 100, seg, 243) == 0);
  const uint8_t addr[6] = {0xa1, 0xa2, 0xa3, 0xa4, 0xa5, 0xa6};
  CHECK(cmdWriteBdAddr(f, sizeof f, addr) == 10 && f[1] == 0x14 && f[4] == 0xa1 && f[9] == 0xa6);

  // The version reply, as Command Complete return parameters.
  const uint8_t ver[] = {0x0e, 18, 0x01, 0x00, 0xfc, 0x00, 0x19, 0x55, 0x13, 0x00, 0x00, 0x00, 0x01, 0x00,
                         0x00, 0x02, 0x00, 0x02, 0x21, 0x40};
  CommandComplete cc;
  QcaVersion v;
  CHECK(parseCommandComplete(ver, sizeof ver, cc) && parseVersion(cc, v));
  CHECK(v.product == 0x13 && v.patch == 1 && v.rom == 0x0200 && v.soc == 0x40210200 && v.romCode == 0x20);
  CHECK(v.controller == 0x02000200);
  cc.retLen = 14;
  CHECK(!parseVersion(cc, v));
  char name[24];
  CHECK(rampatchName(name, sizeof name, 0x20) && !strcmp(name, "gngbtfw20.mbn"));
  CHECK(nvmName(name, sizeof name, 0x20, 0x2e) && !strcmp(name, "gngbtnv20.b2e"));
  CHECK(nvmName(name, sizeof name, 0x20, 0x0b) && !strcmp(name, "gngbtnv20.b0b"));
  CHECK(nvmName(name, sizeof name, 0x20, 0x102) && !strcmp(name, "gngbtnv20.b102"));
  CHECK(nvmName(name, sizeof name, 0x20, 0) && !strcmp(name, "gngbtnv20.bin"));
  CHECK(nvmName(name, sizeof name, 0x20, 0xffff) && !strcmp(name, "gngbtnv20.bin"));
  CHECK(!nvmName(name, 8, 0x20, 0x2e));
  const uint8_t bid[] = {0x0e, 8, 0x01, 0x00, 0xfc, 0x00, 0x23, 0x02, 0x00, 0x2e};
  uint16_t board = 0;
  CHECK(parseCommandComplete(bid, sizeof bid, cc) && parseBoardId(cc, board) && board == 0x2e);
  const uint8_t bi[] = {0x0e, 10, 0x01, 0x00, 0xfc, 0x00, 0x20, 0x04, 'B', 'T', 0x01, 'X'};
  char build[8];
  CHECK(parseCommandComplete(bi, sizeof bi, cc) && parseBuildInfo(cc, build, sizeof build) && !strcmp(build, "BT?X"));
  const uint8_t ack[] = {0x0e, 5, 0x01, 0x00, 0xfc, 0x00, 0x1e};
  CHECK(parseCommandComplete(ack, sizeof ack, cc) && segmentAck(cc));
  const uint8_t lv[] = {0x0e, 12, 0x01, 0x01, 0x10, 0x00, 0x0d, 0x00, 0x00, 0x0d, 0x1d, 0x00, 0x07, 0x00};
  LocalVersion l;
  CHECK(parseCommandComplete(lv, sizeof lv, cc) && parseLocalVersion(cc, l) && l.hci == 0x0d && l.manufacturer == kManufacturerQualcomm);

  // Download plans.
  const uint8_t elf[16] = {0x7f, 'E', 'L', 'F', 1, 1, 1};
  DownloadPlan p = planDownload(elf, 16, kStockRampatchBytes, false);
  CHECK(p.kind == FwKind::elf && p.mode == 3 && p.segments == 957);
  CHECK(!segmentWaits(p, 0, 243) && !segmentWaits(p, 955, 243) && segmentWaits(p, 956, kStockRampatchBytes - 956 * 243));
  uint8_t tlv[16] = {1, 0, 0, 0};
  tlv[14] = 0;
  p = planDownload(tlv, 16, 1000, false);
  CHECK(p.kind == FwKind::tlvPatch && p.mode == 0 && segmentWaits(p, 0, 243));
  tlv[14] = 1;
  CHECK(planDownload(tlv, 16, 1000, false).mode == 1 && !segmentWaits(planDownload(tlv, 16, 1000, false), 0, 243));
  CHECK(planDownload(tlv, 16, 20, false).kind == FwKind::unknown);
  p = planDownload(elf, 16, kStockNvmBytes, true);   // an NVM is a tag file whatever its first bytes
  CHECK(p.kind == FwKind::tlvNvm && p.segments == 56 && segmentWaits(p, 0, 243));
  CHECK(planDownload(elf, 16, 0, false).kind == FwKind::unknown);

  // The NVM patcher.
  for (bool envelope : {false, true}) {
    std::vector<uint8_t> n = makeNvm(envelope, 0x83, 0x00);
    NvmInfo info = patchNvm(n.data(), n.size(), 0x11, 0, 1);
    CHECK(info.ok && info.tags == 4 && info.hci && info.sleep && info.address);
    CHECK(info.hciBefore == 0x83 && info.hciAfter == 0x03 && info.baudAfter == 0x11 && info.sleepAfter == 0x01);
    CHECK(n[info.addressAt] == 0x11 && n[info.addressAt + 5] == 0x66);
    info = patchNvm(n.data(), n.size(), 0x11, 1, -1);
    CHECK(info.ok && info.hciAfter == 0x83 && info.sleepAfter == 0x01);
    info = patchNvm(n.data(), n.size(), 0x00, -1, 0);
    CHECK(info.ok && info.hciAfter == 0x83 && info.baudAfter == 0x00 && info.sleepAfter == 0x00);
  }
  std::vector<uint8_t> n = makeNvm(false, 0, 0);
  CHECK(!patchNvm(n.data(), n.size() - 1, 0x11, 0, 0).ok);    // the list is longer than the file
  n[4 + 12 + 2 + 2] = 0x40;                                   // the address tag's length: 0x40 bytes, past the list
  CHECK(!patchNvm(n.data(), n.size(), 0x11, 0, 0).ok);
  n = makeNvm(false, 0, 0);
  n[0] = 3;                                                   // not a tag list: sent as it is
  NvmInfo other = patchNvm(n.data(), n.size(), 0x11, 0, 0);
  CHECK(other.ok && other.tags == 0);
  CHECK(!patchNvm(n.data(), 3, 0x11, 0, 0).ok);
}

// ----------------------------------------------------------------------------------------------- the simulated controller
// tests/QcaSim.h (shared with bt_bringup_host.cpp), driven here a frame at a time.
static SetupIo simIo(Sim &s)
{
  SetupIo io;
  io.ctx = &s;
  io.send = [](void *c, const uint8_t *b, size_t n) { return static_cast<Sim *>(c)->send(b, n); };
  io.drain = [](void *, unsigned) { return 0; };
  io.event = [](void *c, uint8_t *ev, size_t cap, unsigned) { return static_cast<Sim *>(c)->event(ev, cap); };
  io.hostBaud = [](void *c, uint32_t baud) {
    static_cast<Sim *>(c)->hostBaud = baud;
    static_cast<Sim *>(c)->log.push_back("host baud");
    return 0;
  };
  io.hostFlow = [](void *c, bool on) {
    static_cast<Sim *>(c)->flow = on;
    static_cast<Sim *>(c)->log.push_back(on ? "flow on" : "flow off");
    return 0;
  };
  io.sleepMs = [](void *c, unsigned) { ++static_cast<Sim *>(c)->sleeps; };
  io.nowUs = [](void *) -> uint64_t { return 0; };
  io.fwSize = [](void *c, const char *name, uint32_t *bytes) {
    auto &f = static_cast<Sim *>(c)->files;
    auto it = f.find(name);
    if (it == f.end()) return -1;
    *bytes = uint32_t(it->second.size());
    return 0;
  };
  io.fwRead = [](void *c, const char *name, uint32_t off, uint8_t *to, uint32_t n) {
    auto &f = static_cast<Sim *>(c)->files;
    auto it = f.find(name);
    if (it == f.end() || size_t(off) + n > it->second.size()) return -1;
    std::memcpy(to, it->second.data() + off, n);
    return 0;
  };
  return io;
}

static void testSetupReplyDeadline()
{
  struct Clock {
    uint64_t us = 0;
    std::vector<unsigned> waits;
  } clock;
  SetupIo io;
  io.ctx = &clock;
  io.nowUs = [](void *c) { return static_cast<Clock *>(c)->us; };
  io.event = [](void *c, uint8_t *ev, size_t cap, unsigned timeoutMs) {
    auto &sim = *static_cast<Clock *>(c);
    sim.waits.push_back(timeoutMs);
    sim.us += (timeoutMs < 4 ? timeoutMs : 4) * 1000;
    const uint8_t unrelated[] = {kEvCommandComplete, 4, 1, 0x01, 0x10, 0};
    if (cap < sizeof unrelated) return -1;
    memcpy(ev, unrelated, sizeof unrelated);
    return int(sizeof unrelated);
  };
  const SetupOptions o;
  SetupResult result;
  detail::Setup setup{io, o, result, {}, {}};
  CommandComplete complete;
  CHECK(setup.waitFor(kOpReset, complete, 10) == kSetupTimeout);
  CHECK(clock.us == 10000 && (clock.waits == std::vector<unsigned>{10, 6, 2}) && result.unmatched == 3);
}

static void testSetup()
{
  static uint8_t nvm[16384];
  {
    Sim s;
    stock(s);
    const uint8_t mine[6] = {0x02, 0x00, 0x00, 0xab, 0xcd, 0xef};   // a made-up address, display order
    SetupOptions o;
    o.address = mine;
    SetupResult r;
    const int e = qcaSetup(simIo(s), o, r, nvm, sizeof nvm);
    CHECK(e == kSetupOk && r.error == kSetupOk && r.step == kStepLocalVersion);
    CHECK(r.version.romCode == 0x20 && r.versionAtSpeed.soc == 0x40210200 && r.baud == 3200000);
    CHECK(!strcmp(r.rampatch, "gngbtfw20.mbn") && !strcmp(r.nvm, "gngbtnv20.b2e") && r.boardId == 0x2e && !r.nvmFallback);
    CHECK(s.segments[Sim::kPatch] == 957 && s.received[Sim::kPatch] == s.files["gngbtfw20.mbn"]);
    CHECK(r.rampatchPlan.kind == FwKind::elf && r.nvmPlan.segments == s.segments[Sim::kNvm]);
    CHECK(r.acks == 1 + s.segments[Sim::kNvm] && r.unmatched >= 1);   // the vendor event after the last rampatch segment
    // The NVM the controller got: the HCI tag's in-band sleep bit cleared (ibs = 0) and its baud byte 0x11.
    std::vector<uint8_t> sent = s.received[Sim::kNvm];
    CHECK(sent.size() == s.files["gngbtnv20.b2e"].size());
    CHECK(r.nvmInfo.ok && r.nvmInfo.hciBefore == 0x83 && r.nvmInfo.hciAfter == 0x03 && r.nvmInfo.baudAfter == 0x11);
    CHECK(!strcmp(r.build, "BTFW1") && r.local.manufacturer == kManufacturerQualcomm);
    CHECK(r.addressRead && r.addressIsNvmDefault && r.addressSet && r.addressKept && !r.addressRewritten);
    CHECK(r.reset0 == kSetupOk && r.reset0Status == 0 && s.resets == 3);
    CHECK(s.address[0] == 0xef && s.address[5] == 0x02);
    CHECK(s.periFrames == 1 && s.wakeInds == 1);
    // The order around the speed change: peri frame, flow off, the baud command, the host's speed, flow on.
    std::vector<std::string> want = {"cmd 0c03", "cmd fc00", "peri", "flow off", "cmd fc48", "host baud", "flow on", "cmd fc00"};
    CHECK(s.log.size() > want.size() && std::vector<std::string>(s.log.begin(), s.log.begin() + long(want.size())) == want);
  }
  {
    Sim s;   // the controller does not come to the new speed
    stock(s);
    s.deafAfterBaud = true;
    SetupResult r;
    CHECK(qcaSetup(simIo(s), SetupOptions(), r, nvm, sizeof nvm) == kSetupBaud && r.step == -kStepBaud);
  }
  {
    Sim s;   // no board-specific NVM: the default one; no address given: the default stays and is reported as such
    stock(s);
    s.files.erase("gngbtnv20.b2e");
    s.expect[Sim::kNvm] = uint32_t(s.files["gngbtnv20.bin"].size());
    SetupOptions o;
    o.peri = false;
    o.ibs = 1;
    SetupResult r;
    CHECK(qcaSetup(simIo(s), o, r, nvm, sizeof nvm) == kSetupOk);
    CHECK(r.nvmFallback && !strcmp(r.nvm, "gngbtnv20.bin") && s.periFrames == 0);
    CHECK(r.nvmInfo.hciAfter == 0x83 && r.addressIsNvmDefault && !r.addressSet);
  }
  // piano-bt-nvm-bid: the board NVM when the controller reports board id 0 (the piano unit does; it is board 0x2e).
  CHECK(nvmBoardFor(0, 0x2e) == 0x2e && nvmBoardFor(0xffff, 0x2e) == 0x2e && nvmBoardFor(0x24, 0x2e) == 0x24);
  CHECK(nvmBoardFor(0, 0) == 0 && nvmBoardFor(0, 0xffff) == 0 && nvmBoardFor(0xffff, 0) == 0);
  CHECK(fnv1a32(nullptr, 0) == 0x811c9dc5u && fnv1a32(reinterpret_cast<const uint8_t *>("a"), 1) == 0xe40c292cu);
  {
    Sim s;   // board id 0 + override 0x2e: the board's file
    stock(s);
    s.boardId = 0;
    SetupOptions o;
    o.nvmBoardOverride = 0x2e;
    SetupResult r;
    CHECK(qcaSetup(simIo(s), o, r, nvm, sizeof nvm) == kSetupOk && r.boardIdRead && r.boardId == 0);
    CHECK(!strcmp(r.nvm, "gngbtnv20.b2e") && r.nvmOverride && !r.nvmOverrideMissing && !r.nvmFallback && r.nvmBoard == 0x2e);
    CHECK(r.nvmBoardAsked == 0x2e && r.nvmBytes == s.files["gngbtnv20.b2e"].size());
    CHECK(r.nvmHash == fnv1a32(s.files["gngbtnv20.b2e"].data(), s.files["gngbtnv20.b2e"].size()));
    CHECK(s.received[Sim::kNvm].size() == s.files["gngbtnv20.b2e"].size());
  }
  {
    Sim s;   // board id 0xffff + override 0x2e: the same
    stock(s);
    s.boardId = 0xffff;
    SetupOptions o;
    o.nvmBoardOverride = 0x2e;
    SetupResult r;
    CHECK(qcaSetup(simIo(s), o, r, nvm, sizeof nvm) == kSetupOk && !strcmp(r.nvm, "gngbtnv20.b2e") && r.nvmOverride);
  }
  {
    Sim s;   // board id 0, override 0 (piano-bt-nvm-bid=0): the generic .bin, as before
    stock(s);
    s.boardId = 0;
    s.expect[Sim::kNvm] = uint32_t(s.files["gngbtnv20.bin"].size());
    SetupOptions o;
    o.nvmBoardOverride = 0;
    SetupResult r;
    CHECK(qcaSetup(simIo(s), o, r, nvm, sizeof nvm) == kSetupOk && !strcmp(r.nvm, "gngbtnv20.bin"));
    CHECK(!r.nvmOverride && !r.nvmOverrideMissing && !r.nvmFallback && r.nvmBoard == 0);
    CHECK(r.nvmBytes == s.files["gngbtnv20.bin"].size() && s.received[Sim::kNvm].size() == s.files["gngbtnv20.bin"].size());
  }
  {
    Sim s;   // board id 0, override 0x2e, but no b2e on the partition: .bin, flagged
    stock(s);
    s.boardId = 0;
    s.files.erase("gngbtnv20.b2e");
    s.expect[Sim::kNvm] = uint32_t(s.files["gngbtnv20.bin"].size());
    SetupOptions o;
    o.nvmBoardOverride = 0x2e;
    SetupResult r;
    CHECK(qcaSetup(simIo(s), o, r, nvm, sizeof nvm) == kSetupOk && !strcmp(r.nvm, "gngbtnv20.bin"));
    CHECK(r.nvmOverride && r.nvmOverrideMissing && r.nvmFallback && r.nvmBoard == 0 && r.nvmBoardAsked == 0x2e);
  }
  {
    Sim s;   // a real nonzero board id: never overridden
    stock(s);
    s.boardId = 0x24;
    s.files["gngbtnv20.b24"] = s.files["gngbtnv20.bin"];
    s.expect[Sim::kNvm] = uint32_t(s.files["gngbtnv20.b24"].size());
    SetupOptions o;
    o.nvmBoardOverride = 0x2e;
    SetupResult r;
    CHECK(qcaSetup(simIo(s), o, r, nvm, sizeof nvm) == kSetupOk && r.boardId == 0x24 && !strcmp(r.nvm, "gngbtnv20.b24"));
    CHECK(!r.nvmOverride && !r.nvmOverrideMissing && !r.nvmFallback && r.nvmBoard == 0x24);
  }
  {
    Sim s;   // the board id cannot be read (0) + override: the board's file
    stock(s);
    s.noBoardId = true;
    SetupOptions o;
    o.nvmBoardOverride = 0x2e;
    SetupResult r;
    CHECK(qcaSetup(simIo(s), o, r, nvm, sizeof nvm) == kSetupOk && !r.boardIdRead && !strcmp(r.nvm, "gngbtnv20.b2e") && r.nvmOverride);
  }
  {
    Sim s;   // no NVM at all
    stock(s);
    s.files.erase("gngbtnv20.b2e");
    s.files.erase("gngbtnv20.bin");
    SetupResult r;
    CHECK(qcaSetup(simIo(s), SetupOptions(), r, nvm, sizeof nvm) == kSetupNoFile && r.step == -kStepNvm);
  }
  {
    Sim s;   // the board id cannot be read: the default NVM
    stock(s);
    s.noBoardId = true;
    s.expect[Sim::kNvm] = uint32_t(s.files["gngbtnv20.bin"].size());
    SetupResult r;
    CHECK(qcaSetup(simIo(s), SetupOptions(), r, nvm, sizeof nvm) == kSetupOk && !r.boardIdRead && !strcmp(r.nvm, "gngbtnv20.bin"));
  }
  {
    Sim s;   // a hardware error in the middle of the rampatch (an ELF: the error is the reply to the last segment's wait)
    stock(s);
    s.hwErrorInPatch = true;
    SetupResult r;
    CHECK(qcaSetup(simIo(s), SetupOptions(), r, nvm, sizeof nvm) == kSetupHardwareError && r.hardwareError == 0x0b);
    CHECK(r.step == -kStepRampatch);
  }
  {
    Sim s;   // the reset fails
    stock(s);
    s.resetFails = true;
    SetupResult r;
    CHECK(qcaSetup(simIo(s), SetupOptions(), r, nvm, sizeof nvm) == kSetupStatus && r.lastStatus == 0x03 && r.step == -kStepReset);
  }
  {
    Sim s;   // a malformed version reply
    stock(s);
    s.badVersion = true;
    SetupResult r;
    CHECK(qcaSetup(simIo(s), SetupOptions(), r, nvm, sizeof nvm) == kSetupBadReply && r.step == -kStepVersion);
  }
  {
    Sim s;   // stay at 115200 and stop after the rampatch
    stock(s);
    SetupOptions o;
    o.operBaud = 115200;
    o.stopAfter = kStepRampatch;
    SetupResult r;
    CHECK(qcaSetup(simIo(s), o, r, nvm, sizeof nvm) == kSetupStopped && r.baud == 115200 && s.periFrames == 0);
    CHECK(s.segments[Sim::kPatch] == 957 && s.segments[Sim::kNvm] == 0);
  }
  {
    Sim s;   // an NVM larger than the buffer
    stock(s);
    SetupResult r;
    CHECK(qcaSetup(simIo(s), SetupOptions(), r, nvm, 16) == kSetupBadFile && r.step == -kStepNvm);
  }
  {
    SetupIo none;
    SetupResult r;
    CHECK(qcaSetup(none, SetupOptions(), r, nvm, sizeof nvm) == kSetupArgument);
  }
  {
    Sim s;   // the ROM does not answer HCI_Reset before its patch: noted, the set-up goes on
    stock(s);
    s.romIgnoresReset = true;
    SetupResult r;
    CHECK(qcaSetup(simIo(s), SetupOptions(), r, nvm, sizeof nvm) == kSetupOk && r.reset0 == kSetupTimeout && r.reset0Status == 0xff);
    CHECK(s.resets == 3 && r.step == kStepLocalVersion);
  }
  {
    Sim s;   // without the first reset: the version is the first command
    stock(s);
    SetupOptions o;
    o.resetFirst = false;
    SetupResult r;
    CHECK(qcaSetup(simIo(s), o, r, nvm, sizeof nvm) == kSetupOk && s.log[0] == "cmd fc00" && s.resets == 2);
  }
  {
    Sim s;   // the second reset brings the NVM's default address back: written again once, then it holds
    stock(s);
    s.forgetsAddress = true;
    const uint8_t mine[6] = {0x02, 0x00, 0x00, 0x12, 0x34, 0x56};   // made up, display order
    SetupOptions o;
    o.address = mine;
    SetupResult r;
    CHECK(qcaSetup(simIo(s), o, r, nvm, sizeof nvm) == kSetupOk && r.addressSet && !r.addressKept && r.addressRewritten);
    CHECK(s.address[0] == 0x56 && s.address[5] == 0x02);
  }
  {
    Sim s;   // stop after the first reset, and after the address
    stock(s);
    SetupOptions o;
    o.stopAfter = kStepReset0;
    SetupResult r;
    CHECK(qcaSetup(simIo(s), o, r, nvm, sizeof nvm) == kSetupStopped && s.log.size() == 1);
    Sim t;
    stock(t);
    o.stopAfter = kStepAddress;
    CHECK(qcaSetup(simIo(t), o, r, nvm, sizeof nvm) == kSetupStopped && t.resets == 2);
  }
}

// The SE6 RCG's table: every entry gives its rate through rcgRate, and planRcg's registers say the same.
static void testRcgTable()
{
  for (unsigned i = 0; i < kS6RateCount; ++i) {
    const RcgEntry &e = kS6Table[i];
    CHECK(e.hz == kS6Rates[i]);
    const RcgPlan p = planRcg(e.hz, 0xfff00000u, 0xabcd0000u, 0x12340000u, 0);
    CHECK(p.ok && p.index == i && (p.cfg & 0xfff00000u) == 0xffe00000u);   // bit 20 (hardware control) cleared, the rest kept
    CHECK(rcgRate(p.cfg, p.m, p.n) == e.hz);
    if (p.mnd) CHECK((p.m >> 16) == 0xabcd && (p.n >> 16) == 0x1234);
  }
  const RcgPlan a = planRcg(7372800, 0, 0, 0, 0);
  CHECK(a.mnd && a.m == 384 && a.n == (~(15625u - 384u) & 0xffffu) && a.d == (~15625u & 0xffffu) && a.cfg == ((6u << 8) | 1u | (2u << 12)));
  const RcgPlan b = planRcg(51200000, 0, 0, 0, 0);
  CHECK(b.mnd && b.m == 64 && b.d == (~375u & 0xffffu));
  const RcgPlan c = planRcg(100000000, 0x3000, 0, 0, 0);
  CHECK(c.ok && !c.mnd && c.cfg == ((1u << 8) | 11u) && c.m == 0);
  CHECK(!planRcg(12345, 0, 0, 0, 0).ok);
}

// bt-radio1: RadioRssi buckets the RSSI of advertising and inquiry reports (layouts of the 11-22 trace, addresses zeroed).
static std::vector<uint8_t> extAdv(const std::vector<std::pair<int, uint8_t>> &reports)
{
  std::vector<uint8_t> e = {0x3e, 0, 0x0d, uint8_t(reports.size())};
  for (const auto &[rssi, dataLen] : reports) {
    const uint8_t fixed[24] = {0x10, 0x00, 0x01, 0, 0, 0, 0, 0, 0, 0x01, 0x00, 0xff, 0x7f, uint8_t(int8_t(rssi)), 0, 0, 0, 0, 0, 0,
                               0, 0, 0, dataLen};
    e.insert(e.end(), fixed, fixed + 24);
    for (uint8_t i = 0; i < dataLen; ++i) e.push_back(uint8_t(0xa0 + i));
  }
  e[1] = uint8_t(e.size() - 2);
  return e;
}

static void testRadioRssi()
{
  CHECK(RadioRssi::bucket(-41) == 0 && RadioRssi::bucket(-60) == 0 && RadioRssi::bucket(-61) == 1 && RadioRssi::bucket(-75) == 1);
  CHECK(RadioRssi::bucket(-76) == 2 && RadioRssi::bucket(-90) == 2 && RadioRssi::bucket(-91) == 3 && RadioRssi::bucket(-100) == 3);
  CHECK(RadioRssi::bucket(-101) == 4 && RadioRssi::bucket(-128) == 4);
  {
    RadioRssi r;
    const auto a = extAdv({{-114, 27}});   // the 11-22 trace's typical report: -114 dBm, 27 data bytes
    const auto b = extAdv({{-50, 31}});
    const auto c = extAdv({{-92, 18}, {-65, 17}});   // two reports in one event: the second's RSSI after the first's data
    r.onEvent(a.data(), a.size());
    r.onEvent(b.data(), b.size());
    r.onEvent(c.data(), c.size());
    const auto &s = r.stats();
    CHECK(s.leReports == 4 && s.le[0] == 1 && s.le[1] == 1 && s.le[3] == 1 && s.le[4] == 1 && s.le[2] == 0);
    CHECK(s.leBest == -50 && s.malformed == 0 && s.classicResults == 0);
    auto cut = c;   // a report that runs past the event: counted malformed, the first report still counted
    cut.resize(cut.size() - 20);
    cut[1] = uint8_t(cut.size() - 2);
    r.onEvent(cut.data(), cut.size());
    CHECK(r.stats().malformed == 1 && r.stats().leReports == 5);
    const auto bad = extAdv({{-50, 3}});
    std::vector<uint8_t> wrongLen = bad;
    wrongLen[1] = uint8_t(wrongLen[1] + 1);   // a length byte that does not match: ignored entirely
    r.onEvent(wrongLen.data(), wrongLen.size());
    CHECK(r.stats().leReports == 5);
    auto shortData = b;
    shortData.pop_back();
    shortData[1] = uint8_t(shortData.size() - 2);   // complete H4 frame, truncated final report
    r.onEvent(shortData.data(), shortData.size());
    CHECK(r.stats().malformed == 2 && r.stats().leReports == 5);
  }
  {
    RadioRssi r;
    // Legacy LE Advertising Report: [3e][len][02][1][type][addr type][addr 6][data len][data][rssi].
    std::vector<uint8_t> e = {0x3e, 0, 0x02, 1, 0x00, 0x01, 0, 0, 0, 0, 0, 0, 3, 0x02, 0x01, 0x06, uint8_t(int8_t(-70))};
    e[1] = uint8_t(e.size() - 2);
    r.onEvent(e.data(), e.size());
    std::vector<uint8_t> two = e;   // two legacy reports: field-wise layout, not guessed
    two[3] = 2;
    r.onEvent(two.data(), two.size());
    std::vector<uint8_t> na = e;   // RSSI 127: not available
    na.back() = 127;
    r.onEvent(na.data(), na.size());
    CHECK(r.stats().leReports == 2 && r.stats().le[1] == 1 && r.stats().unavailable == 1 && r.stats().malformed == 1);
    CHECK(r.stats().leBest == -70);
  }
  {
    RadioRssi r;
    const uint8_t complete[] = {0x01, 0x01, 0x00};   // Inquiry Complete, status 0 (121 of them and no result on 11-22)
    for (int i = 0; i < 3; ++i) r.onEvent(complete, sizeof complete);
    // Inquiry Result with RSSI, one response: addr 6, page scan mode, reserved, class 3, clock offset 2, rssi.
    const uint8_t withRssi[] = {0x22, 15, 1, 0, 0, 0, 0, 0, 0, 0x01, 0x00, 0x40, 0x05, 0x25, 0x00, 0x00, uint8_t(int8_t(-58))};
    r.onEvent(withRssi, sizeof withRssi);
    std::vector<uint8_t> eir(257, 0);   // Extended Inquiry Result: one response and 240 EIR bytes
    eir[0] = 0x2f;
    eir[1] = 255;
    eir[2] = 1;
    eir[16] = uint8_t(int8_t(-104));
    r.onEvent(eir.data(), eir.size());
    const uint8_t plain[] = {0x02, 15, 1, 0, 0, 0, 0, 0, 0, 0x01, 0x00, 0x00, 0x40, 0x05, 0x25, 0x00, 0x00};
    r.onEvent(plain, sizeof plain);
    const auto &s = r.stats();
    CHECK(s.inquiries == 3 && s.classicResults == 2 && s.classicNoRssi == 1 && s.classic[0] == 1 && s.classic[4] == 1);
    CHECK(s.classicBest == -58 && s.leReports == 0 && s.malformed == 0);
    const uint8_t shortRssi[] = {0x22, 3, 1, 0, 0};   // a response shorter than 14 bytes
    r.onEvent(shortRssi, sizeof shortRssi);
    CHECK(r.stats().malformed == 1);
  }
  {
    // bt-classic2: the controller's answers to Inquiry and Create Connection (the 11-22 trace: Inquiry status 0, 121 times).
    RadioRssi r;
    CHECK(r.stats().inquiryStatus == 0xff && r.stats().pageStatus == 0xff && r.stats().connectStatus == 0xff);
    const uint8_t inquiryOk[] = {0x0f, 4, 0x00, 1, 0x01, 0x04};
    const uint8_t inquiryBusy[] = {0x0f, 4, 0x0c, 1, 0x01, 0x04};   // Command Disallowed
    const uint8_t pageOk[] = {0x0f, 4, 0x00, 1, 0x05, 0x04};
    const uint8_t other[] = {0x0f, 4, 0x00, 1, 0x19, 0x04};   // Remote Name Request: not counted
    r.onEvent(inquiryOk, sizeof inquiryOk);
    r.onEvent(inquiryBusy, sizeof inquiryBusy);
    r.onEvent(pageOk, sizeof pageOk);
    r.onEvent(other, sizeof other);
    // Connection Complete: status, handle, address, link type, encryption.
    const uint8_t pageTimeout[] = {0x03, 11, 0x04, 0, 0, 0, 0, 0, 0, 0, 0, 0x01, 0};
    const uint8_t aclUp[] = {0x03, 11, 0x00, 0x01, 0x00, 0, 0, 0, 0, 0, 0, 0x01, 0};
    const uint8_t scoUp[] = {0x03, 11, 0x00, 0x02, 0x00, 0, 0, 0, 0, 0, 0, 0x00, 0};   // SCO: not a page result
    const uint8_t request[] = {0x04, 10, 0, 0, 0, 0, 0, 0, 0xc0, 0x05, 0x00, 0x01};
    r.onEvent(pageTimeout, sizeof pageTimeout);
    r.onEvent(pageTimeout, sizeof pageTimeout);
    r.onEvent(aclUp, sizeof aclUp);
    r.onEvent(scoUp, sizeof scoUp);
    r.onEvent(request, sizeof request);
    const auto &s = r.stats();
    CHECK(s.inquiryStarts == 2 && s.inquiryRejects == 1 && s.inquiryStatus == 0x0c);
    CHECK(s.pages == 1 && s.pageRejects == 0 && s.pageStatus == 0x00);
    CHECK(s.connectFails == 2 && s.connected == 1 && s.connectStatus == 0x00 && s.connectRequests == 1);
    CHECK(s.malformed == 0 && s.inquiries == 0 && s.leReports == 0 && s.classicResults == 0);
    const uint8_t shortComplete[] = {0x03, 3, 0x04, 0, 0};
    r.onEvent(shortComplete, sizeof shortComplete);
    CHECK(r.stats().malformed == 1 && r.stats().connectFails == 2);
  }
}

// bt-audio1: the audio counters against the 11-22 controller's real init replies and a synthetic A2DP stream and eSCO call.
static std::vector<uint8_t> hciEvent(uint8_t code, std::vector<uint8_t> p)
{
  p.insert(p.begin(), {code, uint8_t(p.size())});
  return p;
}
static std::vector<uint8_t> hciCommand(uint16_t opcode, std::vector<uint8_t> p)
{
  p.insert(p.begin(), {uint8_t(opcode), uint8_t(opcode >> 8), uint8_t(p.size())});
  return p;
}
static std::vector<uint8_t> hciAcl(uint16_t handle, size_t len)
{
  std::vector<uint8_t> p(4 + len, 0x5a);
  p[0] = uint8_t(handle);
  p[1] = uint8_t(0x20 | handle >> 8);
  p[2] = uint8_t(len);
  p[3] = uint8_t(len >> 8);
  return p;
}
static std::vector<uint8_t> hciSco(uint16_t handle, uint8_t flags, uint8_t len)
{
  std::vector<uint8_t> p(3 + len, 0x33);
  p[0] = uint8_t(handle);
  p[1] = uint8_t(flags << 4 | handle >> 8);
  p[2] = len;
  return p;
}
static void testAudioStats()
{
  H4AudioStats a;
  auto host = [&](uint8_t type, const std::vector<uint8_t> &p) { a.onHost(type, p.data(), p.size()); };
  auto ctrl = [&](uint8_t type, const std::vector<uint8_t> &p) { a.onController(type, p.data(), p.size()); };
  // The tablet's replies (owner-am2 11-22): Read Buffer Size ACL 1024 x 8, SCO 240 x 4; Write Voice Setting 0x0060.
  ctrl(kH4Event, hciEvent(0x0e, {0x01, 0x05, 0x10, 0x00, 0x00, 0x04, 0xf0, 0x08, 0x00, 0x04, 0x00}));
  host(kH4Command, hciCommand(0x0c26, {0x60, 0x00}));
  CHECK(a.stats().buffers && a.stats().aclLength == 1024 && a.stats().scoLength == 240 && a.stats().aclCount == 8 &&
        a.stats().scoCount == 4 && a.stats().voiceSetting == 0x0060 && a.changes() == 2);
  // An LE link (handle 0x040) and a BR/EDR ACL link (0x00b; Connection Complete link type 1).
  ctrl(kH4Event, hciEvent(0x03, {0x00, 0x0b, 0x00, 1, 2, 3, 4, 5, 6, 0x01, 0x00}));
  ctrl(kH4Event, hciEvent(0x03, {0x04, 0x0c, 0x00, 1, 2, 3, 4, 5, 6, 0x01, 0x00}));   // a failed page: no link
  CHECK(a.bredrLinks() == 1);
  // An A2DP burst: 8 media packets of 856 bytes go out, all credits; then 5 come back, with 2 LE completions in the same event.
  for (int i = 0; i < 8; ++i) host(kH4Acl, hciAcl(0x00b, 852));
  host(kH4Acl, hciAcl(0x040, 27));
  CHECK(a.stats().aclTx == 9 && a.stats().bredrTx == 8 && a.outstanding() == 8 && a.stats().bredrPeak == 8 &&
        a.stats().maxAclTx == 852 && a.stats().aclTxBytes == 8 * 852 + 27);
  ctrl(kH4Event, hciEvent(0x13, {0x02, 0x0b, 0x00, 0x05, 0x00, 0x40, 0x00, 0x02, 0x00}));
  CHECK(a.outstanding() == 3 && a.stats().bredrDone == 5 && a.stats().otherDone == 2 && a.stats().completedEvents == 1);
  ctrl(kH4Event, hciEvent(0x13, {0x01, 0x0b, 0x00, 0x05, 0x00}));   // more than outstanding: the rest counted apart
  CHECK(a.outstanding() == 0 && a.stats().bredrDone == 8 && a.stats().overDone == 2);
  ctrl(kH4Event, hciEvent(0x13, {0x02, 0x0b, 0x00, 0x05, 0x00}));   // a pair count that does not match the length
  CHECK(a.stats().malformed == 1 && a.stats().completedEvents == 2);
  // A controller ACL packet (AVDTP response) counts as RX.
  ctrl(kH4Acl, hciAcl(0x00b, 14));
  CHECK(a.stats().aclRx == 1 && a.stats().aclRxBytes == 14);
  // HFP: the host's legacy set-up (as bluetoothd's OI command table suggests), EV3 + 2-EV3 allowed, CVSD 16-bit voice 0x0060.
  host(kH4Command, hciCommand(0x0428, {0x0b, 0x00, 0x40, 0x1f, 0, 0, 0x40, 0x1f, 0, 0, 0x0c, 0x00, 0x60, 0x00, 0x02, 0x88, 0x03}));
  CHECK(a.stats().setupLegacy == 1 && a.stats().packetTypes == 0x0388 && a.stats().voiceOrFormat == 0x0060);
  host(kH4Command, hciCommand(0x0428, {0x0b, 0x00}));   // short: malformed, the last values stay
  CHECK(a.stats().malformed == 2 && a.stats().packetTypes == 0x0388);
  // An enhanced set-up with HCI data paths (0x00/0x00) and a vendor path (0x01) on accept.
  std::vector<uint8_t> enh(59, 0);
  enh[50] = 0x00;
  enh[51] = 0x00;
  enh[56] = 0x08;
  host(kH4Command, hciCommand(0x043d, enh));
  CHECK(a.stats().setupEnhanced == 1 && a.stats().inPath == 0 && a.stats().outPath == 0 && a.stats().packetTypes == 0x0008);
  std::vector<uint8_t> acc(63, 0);
  acc[54] = 0x01;
  acc[55] = 0x01;
  host(kH4Command, hciCommand(0x043e, acc));
  CHECK(a.stats().acceptEnhanced == 1 && a.stats().inPath == 1 && a.stats().outPath == 1);
  // A failed eSCO then a completed one (handle 0x073, eSCO, interval 12, 60/60 bytes, transparent air mode 3).
  ctrl(kH4Event, hciEvent(0x2c, {0x1a, 0x00, 0x00, 1, 2, 3, 4, 5, 6, 0x02, 0, 0, 0, 0, 0, 0, 0x02}));
  ctrl(kH4Event, hciEvent(0x2c, {0x00, 0x73, 0x00, 1, 2, 3, 4, 5, 6, 0x02, 12, 2, 60, 0, 60, 0, 0x03}));
  CHECK(a.stats().syncFailed == 1 && a.stats().syncComplete == 1 && a.syncLinks() == 1 && a.stats().status == 0 &&
        a.stats().linkType == 2 && a.stats().interval == 12 && a.stats().rxLength == 60 && a.stats().txLength == 60 &&
        a.stats().airMode == 3);
  // Voice both ways; one controller packet flagged "possibly invalid" (status 1), one "no data" (2).
  for (int i = 0; i < 4; ++i) host(kH4Sco, hciSco(0x073, 0, 60));
  ctrl(kH4Sco, hciSco(0x073, 0, 60));
  ctrl(kH4Sco, hciSco(0x073, 1, 60));
  ctrl(kH4Sco, hciSco(0x073, 2, 48));
  CHECK(a.stats().scoTx == 4 && a.stats().scoTxBytes == 240 && a.stats().scoRx == 3 && a.stats().scoRxBytes == 168 &&
        a.stats().scoRxFlagged == 2 && a.stats().maxScoTx == 60 && a.stats().maxScoRx == 60);
  ctrl(kH4Event, hciEvent(0x13, {0x01, 0x73, 0x00, 0x02, 0x00}));   // synchronous flow control on: SCO completions apart
  CHECK(a.stats().syncDone == 2 && a.stats().bredrDone == 8);
  ctrl(kH4Event, hciEvent(0x2d, {0x00, 0x73, 0x00, 6, 2, 30, 0, 30, 0}));
  CHECK(a.stats().syncChanged == 1 && a.stats().interval == 6 && a.stats().rxLength == 30);
  ctrl(kH4Event, hciEvent(0x1a, {0x01}));
  CHECK(a.stats().overflows == 1);
  // A length byte that disagrees with the packet: ignored.
  auto bad = hciSco(0x073, 0, 60);
  bad[2] = 61;
  ctrl(kH4Sco, bad);
  CHECK(a.stats().scoRx == 3);
  // Disconnection flushes the link's outstanding packets; a later completion for it counts as other.
  host(kH4Acl, hciAcl(0x00b, 100));
  CHECK(a.outstanding() == 1);
  ctrl(kH4Event, hciEvent(0x05, {0x00, 0x0b, 0x00, 0x13}));
  ctrl(kH4Event, hciEvent(0x05, {0x00, 0x73, 0x00, 0x13}));
  CHECK(a.outstanding() == 0 && a.bredrLinks() == 0 && a.syncLinks() == 0);
  ctrl(kH4Event, hciEvent(0x13, {0x01, 0x0b, 0x00, 0x01, 0x00}));
  CHECK(a.stats().otherDone == 3);
  // HCI Reset clears the links, not the counters; five links do not fit four slots.
  for (uint8_t h = 1; h <= 5; ++h) ctrl(kH4Event, hciEvent(0x03, {0x00, h, 0x00, 1, 2, 3, 4, 5, 6, 0x01, 0x00}));
  CHECK(a.bredrLinks() == 4 && a.stats().full == 1);
  ctrl(kH4Event, hciEvent(0x0e, {0x01, 0x03, 0x0c, 0x00}));
  CHECK(a.bredrLinks() == 0 && a.stats().aclTx == 10 && a.stats().syncComplete == 1);
  // Through the real decoders, split at every offset: a host stream of command + ACL + SCO, a controller stream of events + SCO.
  {
    std::vector<uint8_t> tx, rx;
    auto put = [](std::vector<uint8_t> &s, uint8_t type, const std::vector<uint8_t> &p) {
      s.push_back(type);
      s.insert(s.end(), p.begin(), p.end());
    };
    put(rx, kH4Event, hciEvent(0x03, {0x00, 0x21, 0x00, 1, 2, 3, 4, 5, 6, 0x01, 0x00}));
    put(tx, kH4Command, hciCommand(0x0c26, {0x63, 0x00}));
    put(tx, kH4Acl, hciAcl(0x021, 1021));
    put(tx, kH4Sco, hciSco(0x022, 0, 240));
    put(rx, kH4Sco, hciSco(0x022, 0, 240));
    put(rx, kH4Event, hciEvent(0x13, {0x01, 0x21, 0x00, 0x01, 0x00}));
    for (size_t cut = 0; cut <= tx.size(); cut += 97) {
      H4AudioStats b;
      H4Decoder dt, dr;
      auto sinkT = [&](uint8_t type, const uint8_t *p, size_t n) { if (p) b.onHost(type, p, n); };
      auto sinkR = [&](uint8_t type, const uint8_t *p, size_t n) { if (p) b.onController(type, p, n); };
      dr.feed(rx.data(), 1 + rx[2] + 2, sinkR);   // the Connection Complete first
      dt.feed(tx.data(), cut, sinkT);
      dt.feed(tx.data() + cut, tx.size() - cut, sinkT);
      dr.feed(rx.data() + 1 + rx[2] + 2, rx.size() - (1 + rx[2] + 2), sinkR);
      CHECK(b.stats().voiceSetting == 0x0063 && b.stats().aclTx == 1 && b.stats().maxAclTx == 1021 && b.stats().scoTx == 1 &&
            b.stats().scoRx == 1 && b.stats().bredrDone == 1 && b.outstanding() == 0 && b.stats().malformed == 0);
    }
  }
}

// piano-bt-scotypes: the host's legacy synchronous set-up as the tablet sent it (types 0x02be, voice 0x0060), overridden in place.
static void testScoTypes()
{
  // H4 01 + Setup Synchronous Connection: handle 0x00b, 8000/8000 B/s, max latency 0x000d, voice 0x0060, retx 0x02, types 0x02be.
  const std::vector<uint8_t> setup = {0x01, 0x28, 0x04, 17, 0x0b, 0x00, 0x40, 0x1f, 0, 0, 0x40, 0x1f, 0, 0, 0x0d, 0x00, 0x60, 0x00,
                                      0x02, 0xbe, 0x02};
  // Accept Synchronous Connection Request: address, bandwidths, latency, content format 0x0060, retx, types 0x02be.
  const std::vector<uint8_t> accept = {0x01, 0x29, 0x04, 21, 1, 2, 3, 4, 5, 6, 0x40, 0x1f, 0, 0, 0x40, 0x1f, 0, 0, 0x0d, 0x00,
                                       0x60, 0x00, 0x02, 0xbe, 0x02};
  // An ACL packet whose payload looks like the command, a SCO packet, a short 0x0428 (malformed), an IBS byte between packets.
  std::vector<uint8_t> acl = {0x02, 0x0b, 0x20, 21, 0};
  acl.insert(acl.end(), setup.begin(), setup.end());
  const std::vector<uint8_t> sco = {0x03, 0x73, 0x00, 4, 0xbe, 0x02, 0xbe, 0x02};
  const std::vector<uint8_t> shortSetup = {0x01, 0x28, 0x04, 2, 0xbe, 0x02};
  std::vector<uint8_t> stream;
  for (const std::vector<uint8_t> *p : {static_cast<const std::vector<uint8_t> *>(&acl), &sco, &shortSetup, &setup})
    stream.insert(stream.end(), p->begin(), p->end());
  stream.push_back(kIbsWakeInd);
  stream.insert(stream.end(), accept.begin(), accept.end());
  for (uint16_t types : {uint16_t(0x03c4), uint16_t(0)}) {
    for (size_t cut = 0; cut <= stream.size(); ++cut) {
      H4ScoTypesPatcher p;
      std::vector<uint8_t> s = stream;
      std::vector<H4ScoTypesPatcher::Seen> seen;
      auto sink = [&](const H4ScoTypesPatcher::Seen &x) { seen.push_back(x); };
      p.patch(s.data(), cut, types, sink);
      p.patch(s.data() + cut, s.size() - cut, types, sink);
      CHECK(s.size() == stream.size() && seen.size() == 2 && p.stats().commands == 2 && p.stats().resyncs == 0);
      if (seen.size() != 2) continue;
      CHECK(seen[0].opcode == 0x0428 && seen[0].from == 0x02be && seen[1].opcode == 0x0429 && seen[1].from == 0x02be);
      CHECK(seen[0].to == (types ? types : 0x02be) && seen[1].to == (types ? types : 0x02be));
      CHECK(p.stats().patched == (types ? 2u : 0u));
      size_t diff = 0;   // only the four packet-type bytes may differ
      for (size_t i = 0; i < s.size(); ++i) diff += s[i] != stream[i];
      CHECK(diff == (types ? 4u : 0u));
      const size_t at = acl.size() + sco.size() + shortSetup.size();   // the real command's types, then the accept's
      CHECK(le16(s.data() + at + 4 + 15) == (types ? types : 0x02be));
      CHECK(le16(s.data() + at + setup.size() + 1 + 4 + 19) == (types ? types : 0x02be));
    }
  }
  {   // the override is latched per command: a change after the header does not split the value
    H4ScoTypesPatcher p;
    std::vector<uint8_t> s = setup;
    std::vector<H4ScoTypesPatcher::Seen> seen;
    auto sink = [&](const H4ScoTypesPatcher::Seen &x) { seen.push_back(x); };
    p.patch(s.data(), 4, 0x03c8, sink);
    p.patch(s.data() + 4, s.size() - 4, 0x03c4, sink);
    CHECK(seen.size() == 1 && seen[0].to == 0x03c8 && le16(s.data() + 4 + 15) == 0x03c8);
  }
  {   // through the TX decoder: bt-audio1 then records the types that went to the controller
    H4ScoTypesPatcher p;
    H4AudioStats a;
    H4Decoder d;
    std::vector<uint8_t> s = setup;
    p.patch(s.data(), s.size(), 0x03c4, [](const H4ScoTypesPatcher::Seen &) {});
    d.feed(s.data(), s.size(), [&](uint8_t type, const uint8_t *q, size_t n) { if (q) a.onHost(type, q, n); });
    CHECK(a.stats().setupLegacy == 1 && a.stats().packetTypes == 0x03c4 && a.stats().voiceOrFormat == 0x0060);
  }
}

// piano-bt-esco-hci: the host's legacy synchronous set-up sent as the enhanced command with HCI data paths, the answer mapped back.
static void testEscoHci()
{
  // The tablet's set-up (handle 0x00b, 8000/8000 B/s, latency 0x000d, voice 0x0060, retx 0x02, types 0x02be) and an accept.
  const std::vector<uint8_t> setup = {0x01, 0x28, 0x04, 17, 0x0b, 0x00, 0x40, 0x1f, 0, 0, 0x40, 0x1f, 0, 0, 0x0d, 0x00, 0x60, 0x00,
                                      0x02, 0xbe, 0x02};
  const std::vector<uint8_t> accept = {0x01, 0x29, 0x04, 21, 1, 2, 3, 4, 5, 6, 0x40, 0x1f, 0, 0, 0x40, 0x1f, 0, 0, 0x0a, 0x00,
                                       0x60, 0x00, 0x01, 0x80, 0x03};
  std::vector<uint8_t> acl = {0x02, 0x0b, 0x20, 21, 0};
  acl.insert(acl.end(), setup.begin(), setup.end());
  const std::vector<uint8_t> sco = {0x03, 0x0b, 0x00, 4, 0x28, 0x04, 0x11, 0x22};
  const std::vector<uint8_t> shortSetup = {0x01, 0x28, 0x04, 2, 0xbe, 0x02};
  const std::vector<uint8_t> reset = {0x01, 0x03, 0x0c, 0};
  std::vector<uint8_t> stream;
  for (const std::vector<uint8_t> *p : {static_cast<const std::vector<uint8_t> *>(&acl), &sco, &shortSetup, &reset, &setup})
    stream.insert(stream.end(), p->begin(), p->end());
  stream.push_back(kIbsWakeInd);
  stream.insert(stream.end(), accept.begin(), accept.end());
  auto run = [&](H4SyncEnhancer &e, const std::vector<uint8_t> &in, size_t cut, bool on, std::vector<H4SyncEnhancer::Seen> *seen,
                 bool wbs = false) {
    std::vector<uint8_t> out(H4SyncEnhancer::outCap(in.size()));
    auto sink = [&](const H4SyncEnhancer::Seen &x) { if (seen) seen->push_back(x); };
    size_t w = e.host(in.data(), cut, out.data(), H4SyncEnhancer::outCap(cut), on, wbs, sink);
    w += e.host(in.data() + cut, in.size() - cut, out.data() + w, H4SyncEnhancer::outCap(in.size() - cut), on, wbs, sink);
    out.resize(w);
    return out;
  };
  // Off: byte for byte, split anywhere, nothing seen.
  for (size_t cut = 0; cut <= stream.size(); ++cut) {
    H4SyncEnhancer e;
    std::vector<H4SyncEnhancer::Seen> seen;
    CHECK(run(e, stream, cut, false, &seen) == stream && seen.empty() && e.waiting() == 0 && e.stats().resyncs == 0);
  }
  // On: the set-up and the accept become 0x043d / 0x043e, everything else is unchanged, split anywhere.
  const size_t before = acl.size() + sco.size() + shortSetup.size() + reset.size();
  for (size_t cut = 0; cut <= stream.size(); ++cut) {
    H4SyncEnhancer e;
    std::vector<H4SyncEnhancer::Seen> seen;
    const std::vector<uint8_t> out = run(e, stream, cut, true, &seen);
    CHECK(out.size() == stream.size() + 42 + 42 && seen.size() == 2 && e.stats().converted == 2 && e.waiting() == 2);
    if (out.size() != stream.size() + 84 || seen.size() != 2) continue;
    CHECK(seen[0].opcode == 0x0428 && seen[0].sent == 0x043d && seen[0].voice == 0x0060);
    CHECK(seen[1].opcode == 0x0429 && seen[1].sent == 0x043e && seen[1].voice == 0x0060);
    CHECK(seen[0].air == H4Wbs::kAirCvsd && seen[1].air == H4Wbs::kAirCvsd && e.stats().msbc == 0);   // a CVSD call
    CHECK(std::equal(stream.begin(), stream.begin() + long(before), out.begin()));
    const uint8_t *en = out.data() + before;
    CHECK(en[0] == 0x01 && le16(en + 1) == 0x043d && en[3] == 59);
    const uint8_t *q = en + 4;
    CHECK(le16(q) == 0x000b && le32(q + 2) == 8000 && le32(q + 6) == 8000);
    CHECK(q[10] == 0x02 && q[15] == 0x02 && le16(q + 20) == 60 && le16(q + 22) == 60);       // CVSD over the air, frame 60
    CHECK(le32(q + 24) == 16000 && le32(q + 28) == 16000 && q[32] == 0x04 && q[37] == 0x04);  // host side: 16-bit linear PCM
    CHECK(le16(q + 42) == 16 && le16(q + 44) == 16 && q[46] == 2 && q[47] == 2 && q[48] == 0 && q[49] == 0);
    CHECK(q[50] == 0x00 && q[51] == 0x00 && q[52] == 16 && q[53] == 16);                       // HCI both ways
    CHECK(le16(q + 54) == 0x000d && le16(q + 56) == 0x02be && q[58] == 0x02);
    CHECK(out[before + 63] == kIbsWakeInd);
    const uint8_t *ea = out.data() + before + 64;
    CHECK(ea[0] == 0x01 && le16(ea + 1) == 0x043e && ea[3] == 63);
    const uint8_t *r = ea + 4;
    CHECK(r[0] == 1 && r[5] == 6 && le32(r + 6) == 8000 && le32(r + 10) == 8000 && r[14] == 0x02 && r[19] == 0x02 && r[36] == 0x04 && r[41] == 0x04);
    CHECK(r[54] == 0x00 && r[55] == 0x00 && le16(r + 58) == 0x000a && le16(r + 60) == 0x0380 && r[62] == 0x01);
    // bt-audio1 sees what went to the controller: the enhanced variants with paths 00/00.
    H4AudioStats a;
    H4Decoder d;
    d.feed(out.data(), out.size(), [&](uint8_t type, const uint8_t *p, size_t n) { if (p) a.onHost(type, p, n); });
    CHECK(a.stats().setupEnhanced == 1 && a.stats().acceptEnhanced == 1 && a.stats().setupLegacy == 0 && a.stats().inPath == 0 &&
          a.stats().outPath == 0 && a.stats().malformed == 1 && a.stats().maxLatency == 0x000a && a.stats().retransmission == 0x01);
  }
  {   // other voice settings go out unchanged (u-law air); transparent (0x0063) becomes transparent both sides
    std::vector<uint8_t> ulaw = setup;
    ulaw[16] = 0x61;
    H4SyncEnhancer e;
    std::vector<H4SyncEnhancer::Seen> seen;
    CHECK(run(e, ulaw, 7, true, &seen) == ulaw && seen.size() == 1 && seen[0].sent == 0x0428 && e.stats().skipped == 1 &&
          e.waiting() == 0);
    std::vector<uint8_t> transp = setup;
    transp[16] = 0x63;
    const std::vector<uint8_t> out = run(e, transp, 3, true, nullptr);
    CHECK(out.size() == 63 && le16(out.data() + 1) == 0x043d && out[4 + 10] == 0x03 && out[4 + 32] == 0x03 && out[4 + 52] == 1 &&
          le32(out.data() + 4 + 24) == 8000 && out[4 + 50] == 0 && e.waiting() == 1);
  }
  {   // the packet-type override comes first and is carried into the enhanced command
    H4ScoTypesPatcher p;
    H4SyncEnhancer e;
    std::vector<uint8_t> s = setup;
    p.patch(s.data(), s.size(), 0x03c4, [](const H4ScoTypesPatcher::Seen &) {});
    const std::vector<uint8_t> out = run(e, s, 0, true, nullptr);
    CHECK(out.size() == 63 && le16(out.data() + 4 + 56) == 0x03c4);
  }
  // Controller side, as flushRx drives it: map in place, hand over all but holdBack(), keep the rest for the next read.
  auto rx = [](H4SyncEnhancer &e, const std::vector<uint8_t> &in, const std::vector<size_t> &cuts) {
    std::vector<uint8_t> buf, delivered;
    size_t observed = 0, at = 0;
    std::vector<size_t> ends = cuts;
    ends.push_back(in.size());
    for (size_t end : ends) {
      buf.insert(buf.end(), in.begin() + long(at), in.begin() + long(end));
      at = end;
      e.controller(buf.data(), observed, buf.size());
      observed = buf.size();
      const size_t held = e.holdBack();
      CHECK(held <= 6 && held <= buf.size());
      const size_t ready = buf.size() - held;
      delivered.insert(delivered.end(), buf.begin(), buf.begin() + long(ready));
      buf.erase(buf.begin(), buf.begin() + long(ready));
      observed -= ready;
    }
    CHECK(buf.empty());
    return delivered;
  };
  const std::vector<uint8_t> nocp = {0x04, 0x13, 0x05, 0x01, 0x0b, 0x00, 0x01, 0x00};
  const std::vector<uint8_t> csSetup = {0x04, 0x0f, 0x04, 0x00, 0x01, 0x3d, 0x04};
  const std::vector<uint8_t> csAccept = {0x04, 0x0f, 0x04, 0x12, 0x01, 0x3e, 0x04};
  const std::vector<uint8_t> scoRx = {0x03, 0x0b, 0x00, 3, 0x3d, 0x04, 0x0f};
  const std::vector<uint8_t> syncDone = {0x04, 0x2c, 17, 0x00, 0x0c, 0x00, 1, 2, 3, 4, 5, 6, 0x02, 0x0c, 0x06, 0x3c, 0x00, 0x3c, 0x00, 0x02};
  std::vector<uint8_t> ctl;
  for (const std::vector<uint8_t> *p : {&nocp, &scoRx, &csSetup, &syncDone, &csAccept})
    ctl.insert(ctl.end(), p->begin(), p->end());
  std::vector<uint8_t> want = ctl;
  want[nocp.size() + scoRx.size() + 5] = 0x28;
  want[nocp.size() + scoRx.size() + csSetup.size() + syncDone.size() + 5] = 0x29;
  auto armed = [&]() {
    H4SyncEnhancer e;
    std::vector<uint8_t> in = setup;
    in.push_back(kIbsWakeInd);
    in.insert(in.end(), accept.begin(), accept.end());
    std::vector<uint8_t> out(H4SyncEnhancer::outCap(in.size()));
    e.host(in.data(), in.size(), out.data(), out.size(), true, false, [](const H4SyncEnhancer::Seen &) {});
    return e;
  };
  for (size_t cut = 0; cut <= ctl.size(); ++cut) {
    H4SyncEnhancer e = armed();
    CHECK(rx(e, ctl, {cut}) == want && e.stats().mapped == 2 && e.waiting() == 0 && e.stats().lastStatus == 0x12);
  }
  {   // one byte per read
    H4SyncEnhancer e = armed();
    std::vector<size_t> cuts;
    for (size_t i = 1; i < ctl.size(); ++i) cuts.push_back(i);
    CHECK(rx(e, ctl, cuts) == want && e.stats().mapped == 2);
  }
  {   // nothing waiting: a controller's own 0x043d answer passes unchanged, and nothing is held
    H4SyncEnhancer e;
    CHECK(rx(e, ctl, {6, 17}) == ctl && e.stats().mapped == 0);
  }
  {   // an HCI Reset's Command Complete forgets the waiting commands; a later 0x043d answer is not rewritten
    H4SyncEnhancer e = armed();
    std::vector<uint8_t> in = {0x04, 0x0e, 0x04, 0x01, 0x03, 0x0c, 0x00};
    in.insert(in.end(), csSetup.begin(), csSetup.end());
    CHECK(rx(e, in, {3}) == in && e.waiting() == 0 && e.stats().mapped == 0);
  }
  {   // a Command Complete for the enhanced opcode (a controller that answers that way) is mapped too, with its status
    H4SyncEnhancer e = armed();
    std::vector<uint8_t> in = {0x04, 0x0e, 0x04, 0x01, 0x3d, 0x04, 0x01};
    std::vector<uint8_t> w = in;
    w[4] = 0x28;
    CHECK(rx(e, in, {5}) == w && e.stats().mapped == 1 && e.stats().lastStatus == 0x01 && e.waiting() == 1);
  }
  {   // reset() drops held state and waiting commands
    H4SyncEnhancer e = armed();
    e.reset();
    CHECK(e.waiting() == 0 && e.holdBack() == 0);
  }
}

// bt-sco-split: a controller SCO packet of exactly 2 x the negotiated rx-len is re-framed as two rx-len packets (the same handle
// and packet-status flags, the header rebuilt per half, the first half first); rx-len itself and any other length pass unchanged
// (a 90-byte packet counts odd); the switch off and an unknown rx-len are the identity; the split stream through the real decoder
// drives the audio counters the way flushRx wires them (max-rx 60, flagged halves counted).
static void testScoSplit()
{
  // Synchronous Connection Complete: handle 0x073, eSCO, interval 12, rx-len 60, tx-len 60, air mode 2 (the tablet's call).
  const std::vector<uint8_t> sync = {0x04, 0x2c, 17, 0x00, 0x73, 0x00, 1, 2, 3, 4, 5, 6, 0x02, 12, 2, 60, 0, 60, 0, 0x02};
  // Synchronous Connection Changed: status 0, handle 0x073, interval 6, rx-len 30, tx-len 30.
  const std::vector<uint8_t> changed = {0x04, 0x2d, 9, 0x00, 0x73, 0x00, 6, 2, 30, 0, 30, 0};
  auto frame = [](uint8_t flags, size_t len, uint8_t first) {
    std::vector<uint8_t> s = hciSco(0x073, flags, uint8_t(len));
    s.insert(s.begin(), kH4Sco);
    for (size_t i = 0; i < len; ++i) s[4 + i] = uint8_t(first + i);
    return s;
  };
  H4ScoSplitter::Stats st{};
  auto run = [&](const std::vector<uint8_t> &in, bool enabled, const std::vector<size_t> &cuts, H4ScoSplitter::Stats &st) {
    H4ScoSplitter s;
    std::vector<uint8_t> out;
    size_t at = 0;
    for (size_t i = 0; i <= cuts.size(); ++i) {   // the cuts chunk the stream; the tail is always fed
      const size_t end = i < cuts.size() ? std::min(cuts[i], in.size()) : in.size();
      while (at < end) {   // a feed that defers a completed packet is called again until the chunk is consumed
        uint8_t buf[400];   // one emission is at most 4 + 255 bytes
        const H4ScoSplitter::Fed fed = s.feed(in.data() + at, end - at, buf, sizeof buf, enabled, [](const H4ScoSplitter::Seen &) {});
        if (!fed.in && !fed.out) break;
        out.insert(out.end(), buf, buf + long(fed.out));
        at += fed.in;
      }
    }
    for (;;) {   // what the last chunk could not write goes out on the next call, as on the pad
      uint8_t buf[400];
      const H4ScoSplitter::Fed fed = s.feed(in.data() + at, 0, buf, sizeof buf, enabled, [](const H4ScoSplitter::Seen &) {});
      if (!fed.out) break;
      out.insert(out.end(), buf, buf + long(fed.out));
    }
    st = s.stats();
    return out;
  };
  const std::vector<uint8_t> coalesced = frame(0, 120, 0);
  std::vector<uint8_t> in = sync, want = sync;
  const std::vector<uint8_t> first = frame(0, 60, 0), second = frame(0, 60, 60);
  in.insert(in.end(), coalesced.begin(), coalesced.end());
  want.insert(want.end(), first.begin(), first.end());
  want.insert(want.end(), second.begin(), second.end());
  {   // one feed, every cut, one byte per read: the same two packets in order
    st = {};
    CHECK(run(in, true, {in.size()}, st) == want && st.split == 1 && st.oddLen == 0);
    for (size_t c = 1; c <= in.size(); ++c) {
      st = {};
      CHECK(run(in, true, {c}, st) == want && st.split == 1 && st.oddLen == 0);
    }
    std::vector<size_t> ones(in.size(), 1);
    st = {};
    CHECK(run(in, true, ones, st) == want && st.split == 1);
  }
  {   // the negotiated length itself passes unchanged, twice-coalesced splits twice, a 90-byte packet counts odd
    std::vector<uint8_t> v = sync, w = sync;
    const auto plain = frame(0, 60, 0), twice = frame(0, 120, 7), odd = frame(0, 90, 0);
    v.insert(v.end(), plain.begin(), plain.end());
    v.insert(v.end(), twice.begin(), twice.end());
    v.insert(v.end(), odd.begin(), odd.end());
    w.insert(w.end(), plain.begin(), plain.end());
    const auto h1 = frame(0, 60, 7), h2 = frame(0, 60, 67);
    w.insert(w.end(), h1.begin(), h1.end());
    w.insert(w.end(), h2.begin(), h2.end());
    w.insert(w.end(), odd.begin(), odd.end());
    st = {};
    CHECK(run(v, true, {40, v.size()}, st) == w && st.split == 1 && st.oddLen == 1);
  }
  {   // the switch off and an unknown rx-len are the identity; no counters
    st = {};
    CHECK(run(in, false, {7, in.size()}, st) == in && st.split == 0 && st.oddLen == 0);
    st = {};
    CHECK(run(coalesced, true, {30, coalesced.size()}, st) == coalesced && st.split == 0 && st.oddLen == 0);
  }
  {   // a buffer too small for one emission: the completed packet waits whole and goes out on a later call, in order
    H4ScoSplitter s;
    std::vector<uint8_t> out;
    size_t at = 0;
    while (at < in.size() || !s.idle()) {
      uint8_t buf[130];   // the split emission is 128 bytes: it does not fit behind the 20-byte event, and waits
      const H4ScoSplitter::Fed fed = s.feed(in.data() + at, in.size() - at, buf, sizeof buf, true, [](const H4ScoSplitter::Seen &) {});
      if (!fed.in && !fed.out) break;
      out.insert(out.end(), buf, buf + long(fed.out));
      at += fed.in;
    }
    CHECK(out == want && s.stats().split == 1 && s.stats().oddLen == 0);
  }
  {   // the packet-status flags are copied to both halves
    const auto flagged = frame(1, 120, 0);
    std::vector<uint8_t> v = sync, w = sync;
    v.insert(v.end(), flagged.begin(), flagged.end());
    const auto f1 = frame(1, 60, 0), f2 = frame(1, 60, 60);
    w.insert(w.end(), f1.begin(), f1.end());
    w.insert(w.end(), f2.begin(), f2.end());
    st = {};
    CHECK(run(v, true, {in.size()}, st) == w && st.split == 1);
  }
  {   // a Synchronous Connection Changed re-targets the length: rx-len 30, a 60-byte packet becomes two 30-byte packets
    std::vector<uint8_t> v = changed, w = changed;
    const auto pkt = frame(0, 60, 0), h1 = frame(0, 30, 0), h2 = frame(0, 30, 30);
    v.insert(v.end(), pkt.begin(), pkt.end());
    w.insert(w.end(), h1.begin(), h1.end());
    w.insert(w.end(), h2.begin(), h2.end());
    st = {};
    CHECK(run(v, true, {5, v.size()}, st) == w && st.split == 1);
  }
  {   // an IBS sleep byte before the set-up passes through; a failed Changed (status != 0) leaves the length
    std::vector<uint8_t> v = {kIbsSleepInd}, w = {kIbsSleepInd};
    v.insert(v.end(), sync.begin(), sync.end());
    w.insert(w.end(), sync.begin(), sync.end());
    v.insert(v.end(), coalesced.begin(), coalesced.end());
    w.insert(w.end(), first.begin(), first.end());
    w.insert(w.end(), second.begin(), second.end());
    st = {};
    CHECK(run(v, true, {v.size()}, st) == w && st.split == 1);
    std::vector<uint8_t> f = changed;
    f[3] = 0x12;   // the Changed answer with an error status: rx-len stays 60
    std::vector<uint8_t> v2 = sync, w2 = sync;
    v2.insert(v2.end(), f.begin(), f.end());
    v2.insert(v2.end(), coalesced.begin(), coalesced.end());
    w2.insert(w2.end(), f.begin(), f.end());
    w2.insert(w2.end(), first.begin(), first.end());
    w2.insert(w2.end(), second.begin(), second.end());
    st = {};
    CHECK(run(v2, true, {v2.size()}, st) == w2 && st.split == 1);
  }
  {   // the split stream through the real decoder: the audio counters see two 60-byte packets, flags and all
    H4Decoder d;
    H4AudioStats a;
    H4ScoSplitter s;
    std::vector<uint8_t> v = sync, buf;
    const auto flagged = frame(1, 120, 0);
    v.insert(v.end(), flagged.begin(), flagged.end());
    for (size_t at = 0; at < v.size();) {
      uint8_t tmp[400];
      const H4ScoSplitter::Fed fed = s.feed(v.data() + at, v.size() - at, tmp, sizeof tmp, true, [](const H4ScoSplitter::Seen &) {});
      buf.insert(buf.end(), tmp, tmp + long(fed.out));
      at += fed.in;
    }
    d.feed(buf.data(), buf.size(), [&](uint8_t type, const uint8_t *p, size_t n) {
      if (p) a.onController(type, p, n);
    });
    CHECK(a.stats().scoRx == 2 && a.stats().scoRxBytes == 120 && a.stats().maxScoRx == 60 && a.stats().scoRxFlagged == 2);
  }
}

// piano-bt-wbs=1 (HciH4.h H4Wbs): the wideband lane's detection and pass-through, strictly opt-in. Checked here: the H2
// framing facts (the four sync words), the voice-setting classification (0x0060 CVSD, air-mode-3 transparent, anything else
// neither), the default-off byte identity, the wire equality of wbs on/off (the switch arms counting only), the CVSD call
// untouched while wbs is on, the mSBC transparent conversion preserved with the host's eSCO T2 parameters (air coding
// transparent 0x03 both ways, host coding transparent, frame 60, 8000 B/s, unit 1, latency/types/retx as sent), and the
// 120 -> 2 x 60 split of H2-framed mSBC rx keeping a sync word at each half's start (flags copied, the split stream driving
// the H2 counter the way the kext's wbsObserve does).
static void testWbs()
{
  const uint8_t h2[4] = {0x08, 0x38, 0xc8, 0xf8};   // the two sequence bits alternate; all four are H2 sync words
  for (const uint8_t w : h2) {
    const uint8_t p[2] = {0x01, w};
    CHECK(H4Wbs::h2Sync(p));
  }
  const uint8_t notH2[][2] = {{0x01, 0x00}, {0x01, 0x09}, {0x02, 0x08}, {0x38, 0x01}, {0x01, 0xc9}};
  for (const auto &p : notH2) CHECK(!H4Wbs::h2Sync(p));
  CHECK(H4Wbs::cvsdVoice(0x0060) && !H4Wbs::transparentVoice(0x0060));
  CHECK(H4Wbs::transparentVoice(0x0063) && H4Wbs::transparentVoice(0x0043) && !H4Wbs::cvsdVoice(0x0063));
  CHECK(!H4Wbs::transparentVoice(0x0061) && !H4Wbs::cvsdVoice(0x0061));   // u-law: neither

  // The tablet's CVSD set-up (voice 0x0060) and the mSBC one bluetoothd would send after a future daemon-side WBS arm:
  // voice 0x0063 (16-bit linear, transparent air), the HFP 1.8 T2 eSCO parameters (max latency 8 ms, EV3, retx 0x01).
  const std::vector<uint8_t> cvsd = {0x01, 0x28, 0x04, 17, 0x0b, 0x00, 0x40, 0x1f, 0, 0, 0x40, 0x1f, 0, 0, 0x0d, 0x00, 0x60, 0x00,
                                     0x02, 0xbe, 0x02};
  std::vector<uint8_t> msbc = cvsd;
  msbc[14] = 0x08;   // max latency 8 (T2)
  msbc[16] = 0x63;   // voice: 16-bit linear PCM, transparent air mode
  msbc[18] = 0x01;   // retransmission effort
  msbc[19] = 0x08;   // packet types: EV3
  msbc[20] = 0x00;
  const auto convert = [](const std::vector<uint8_t> &in, bool wbs, H4SyncEnhancer::Stats &st) {
    H4SyncEnhancer e;
    std::vector<H4SyncEnhancer::Seen> seen;
    std::vector<uint8_t> out(H4SyncEnhancer::outCap(in.size()));
    const size_t w = e.host(in.data(), in.size(), out.data(), out.size(), true, wbs, [&](const H4SyncEnhancer::Seen &s) { seen.push_back(s); });
    out.resize(w);
    st = e.stats();
    CHECK(seen.size() == 1);
    return std::make_pair(out, seen.empty() ? H4SyncEnhancer::Seen{} : seen[0]);
  };
  {   // the default off is byte for byte; esco-hci on, wbs on or off: the same wire bytes, only the counting differs
    H4SyncEnhancer::Stats stOff{}, stNoWbs{}, stWbs{};
    const auto off = convert(cvsd, false, stOff);        // conversion happens (esco-hci=1); wbs only feeds the counters
    const auto noWbs = convert(cvsd, false, stNoWbs);
    const auto wbs = convert(cvsd, true, stWbs);
    CHECK(off.first == noWbs.first && noWbs.first == wbs.first);
    CHECK(stNoWbs.msbc == 0 && stWbs.msbc == 0 && stWbs.converted == 1);   // a CVSD conversion is never counted mSBC
    CHECK(wbs.second.air == H4Wbs::kAirCvsd);
  }
  {   // CVSD untouched while wbs=1: the conversion bytes equal the wbs=0 ones, air CVSD, msbc stays 0
    H4SyncEnhancer::Stats a{}, b{};
    const auto withWbs = convert(cvsd, true, a);
    const auto without = convert(cvsd, false, b);
    CHECK(withWbs.first == without.first && withWbs.second.air == H4Wbs::kAirCvsd && a.msbc == 0 && b.msbc == 0);
    const uint8_t *q = withWbs.first.data() + 4;
    CHECK(q[10] == 0x02 && q[32] == 0x04 && q[52] == 16);   // air CVSD, host linear PCM, transport unit 16
  }
  {   // mSBC preserved: transparent conversion with the host's T2 latency/types/retx carried over, counted once with wbs on
    H4SyncEnhancer::Stats noWbs{}, wbs{};
    const auto a = convert(msbc, false, noWbs);
    const auto b = convert(msbc, true, wbs);
    CHECK(a.first == b.first);                              // the wire never depends on the switch
    CHECK(noWbs.msbc == 0 && wbs.msbc == 1 && wbs.converted == 1);
    CHECK(b.second.air == H4Wbs::kAirTransparent && b.second.voice == 0x0063 && b.second.sent == 0x043d);
    const uint8_t *q = b.first.data() + 4;
    CHECK(le16(q) == 0x000b && le32(q + 2) == 8000 && le32(q + 6) == 8000);
    CHECK(q[10] == 0x03 && q[15] == 0x03);                  // air coding transparent, transmit and receive
    CHECK(le16(q + 20) == 60 && le16(q + 22) == 60);        // codec frame 60 (one H2 frame per packet)
    CHECK(le32(q + 24) == 8000 && le32(q + 28) == 8000);    // 8000 B/s of eSCO wire rate for the 16 kHz sample rate
    CHECK(q[32] == 0x03 && q[37] == 0x03);                  // input/output coding transparent
    CHECK(le16(q + 42) == 16 && le16(q + 44) == 16 && q[46] == 2 && q[47] == 2 && q[48] == 0 && q[49] == 0);
    CHECK(q[50] == 0x00 && q[51] == 0x00 && q[52] == 1 && q[53] == 1);   // HCI both ways, transport unit 1
    CHECK(le16(q + 54) == 0x0008 && le16(q + 56) == 0x0008 && q[58] == 0x01);   // the host's T2 eSCO parameters, as sent
  }
  {   // H2-framed mSBC rx: a coalesced 120-B packet splits at rx-len 60 keeping a sync word at each half's start
    auto msbcPkt = [h2](unsigned which, uint8_t flags) {
      std::vector<uint8_t> p = hciSco(0x073, flags, 120);
      p.insert(p.begin(), kH4Sco);
      p[4] = 0x01;
      p[5] = h2[which & 3];            // first half's H2 sequence word
      p[4 + 60] = 0x01;
      p[5 + 60] = h2[(which + 1) & 3];   // second half's
      for (size_t i = 6; i < 124; ++i) if (i != 4 + 60 && i != 5 + 60) p[i] = uint8_t(0x40 + i);
      return p;
    };
    H4ScoSplitter::Stats st{};
    auto run = [&](const std::vector<uint8_t> &in, const std::vector<size_t> &cuts) {
      H4ScoSplitter s;
      std::vector<uint8_t> out;
      size_t at = 0;
      std::vector<size_t> ends = cuts;
      ends.push_back(in.size());
      for (size_t end : ends) {
        while (at < end) {
          uint8_t buf[400];
          const H4ScoSplitter::Fed fed = s.feed(in.data() + at, end - at, buf, sizeof buf, true, [](const H4ScoSplitter::Seen &) {});
          if (!fed.in && !fed.out) break;
          out.insert(out.end(), buf, buf + long(fed.out));
          at += fed.in;
        }
      }
      for (;;) {
        uint8_t buf[400];
        const H4ScoSplitter::Fed fed = s.feed(in.data() + at, 0, buf, sizeof buf, true, [](const H4ScoSplitter::Seen &) {});
        if (!fed.out) break;
        out.insert(out.end(), buf, buf + long(fed.out));
      }
      st = s.stats();
      return out;
    };
    // Synchronous Connection Complete: rx-len 60, air coding transparent 0x03 (the mSBC link).
    const std::vector<uint8_t> sync = {0x04, 0x2c, 17, 0x00, 0x73, 0x00, 1, 2, 3, 4, 5, 6, 0x02, 12, 2, 60, 0, 60, 0, 0x03};
    const auto half = [](const std::vector<uint8_t> &pkt, size_t off) {   // the splitter rebuilds the header with rx-len 60
      std::vector<uint8_t> h = {kH4Sco, pkt[1], pkt[2], 60};
      h.insert(h.end(), pkt.begin() + long(4 + off), pkt.begin() + long(4 + off + 60));
      return h;
    };
    for (unsigned which = 0; which < 4; ++which) {
      const auto pkt = msbcPkt(which, 0);
      std::vector<uint8_t> in = sync, want = sync;
      in.insert(in.end(), pkt.begin(), pkt.end());
      const auto h1 = half(pkt, 0), h2half = half(pkt, 60);
      want.insert(want.end(), h1.begin(), h1.end());
      want.insert(want.end(), h2half.begin(), h2half.end());
      for (const size_t cut : {size_t(8), in.size()}) {
        st = {};
        const std::vector<uint8_t> out = run(in, {cut});
        CHECK(out == want && st.split == 1 && st.oddLen == 0);
        // The halves are H2 frames: the kext's wbsObserve rule (len 60, sync word) counts both.
        H4Decoder d;
        unsigned h2Frames = 0, scoPackets = 0;
        d.feed(out.data(), out.size(), [&](uint8_t type, const uint8_t *p, size_t n) {
          if (!p) return;
          if (type == kH4Sco) {
            ++scoPackets;
            if (n >= 6 && p[2] == 60 && H4Wbs::h2Sync(p + 3)) ++h2Frames;
          }
        });
        CHECK(scoPackets == 2 && h2Frames == 2);
        CHECK(out[sync.size() + 4] == 0x01 && out[sync.size() + 5] == h2[which & 3]);
        CHECK(out[sync.size() + 64 + 4] == 0x01 && out[sync.size() + 64 + 5] == h2[(which + 1) & 3]);
      }
    }
    {   // flagged halves keep the packet-status flags, as on the CVSD path
      const auto pkt = msbcPkt(2, 1);
      std::vector<uint8_t> in = sync, want = sync;
      in.insert(in.end(), pkt.begin(), pkt.end());
      const auto h1 = half(pkt, 0), h2half = half(pkt, 60);
      want.insert(want.end(), h1.begin(), h1.end());
      want.insert(want.end(), h2half.begin(), h2half.end());
      st = {};
      CHECK(run(in, {in.size()}) == want && st.split == 1);
      CHECK(want[sync.size() + 1] == 0x73 && want[sync.size() + 2] == 0x10);   // flags in the header
      CHECK(want[sync.size() + 65] == 0x73 && want[sync.size() + 66] == 0x10);
    }
    {   // a CVSD link (air 0x02) with the same shape splits the same way: the lane does not change the framing
      std::vector<uint8_t> cvsdSync = sync;
      cvsdSync.back() = 0x02;
      const auto pkt = msbcPkt(0, 0);
      std::vector<uint8_t> in = cvsdSync, want = cvsdSync;
      in.insert(in.end(), pkt.begin(), pkt.end());
      const auto h1 = half(pkt, 0), h2half = half(pkt, 60);
      want.insert(want.end(), h1.begin(), h1.end());
      want.insert(want.end(), h2half.begin(), h2half.end());
      st = {};
      CHECK(run(in, {5, in.size()}) == want && st.split == 1);
    }
  }
}

int main()
{
  testSurveyGates();
  testDecoders();
  testSmmu();
  testClockPlan();
  testUartPlan();
  testH4();
  testH4LengthLimits();
  testUartRing();
  testLeMask();
  testLeReady();
  testRadioRssi();
  testAudioStats();
  testScoTypes();
  testEscoHci();
  testWbs();
  testScoSplit();
  testCodec();
  testSetup();
  testSetupReplyDeadline();
  testRcgTable();
  if (failures) {
    std::printf("bt_host: %d failure(s)\n", failures);
    return 1;
  }
  std::printf("bt_host: all tests passed\n");
  return 0;
}
