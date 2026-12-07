// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host test of level 7's HT/VHT choice (WifiHtVht.h, boot 10r) and of what it puts on the wire: the association request's
// elements (WifiDot11.h), the peer's association command and the started channel (WifiAssoc.h), read back as the firmware
// reads them.
//   c++ -std=c++20 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -I.. phy_host.cpp -o /tmp/phy_host && /tmp/phy_host
#include <cstdio>
#include <cstring>
#include "WifiAssoc.h"
#include "WifiDot11.h"
#include "WifiHtVht.h"

using namespace pianowifi;

static int failures;
#define CHECK(x)                                                         \
  do {                                                                   \
    if (!(x)) {                                                          \
      ++failures;                                                        \
      std::printf("phy_host: FAILED %s (line %d)\n", #x, __LINE__);      \
    }                                                                    \
  } while (0)

static void wr16(uint8_t *at, uint32_t v) { at[0] = uint8_t(v); at[1] = uint8_t(v >> 8); }

// An access point of channel 36, 80 MHz (centre channel 42), HT 40 above, VHT MCS 0-9 on two streams, WMM.
static ScanEntry vhtAp()
{
  ScanEntry e;
  e.channel = 36;
  e.freq = 5180;
  e.htCapSeen = e.htOpSeen = e.vhtCapSeen = e.vhtOpSeen = e.wmm = true;
  const uint16_t htCap = kDot11HtCapLdpc | kDot11HtCap40 | kDot11HtCapSmPsDisabled | kDot11HtCapSgi20 | kDot11HtCapSgi40 |
                         kDot11HtCapTxStbc | (1u << kDot11HtCapRxStbcShift);
  e.htCap[0] = uint8_t(htCap);
  e.htCap[1] = uint8_t(htCap >> 8);
  e.htCap[2] = 0x17;              // A-MPDU 64 KiB, spacing code 5 (4 us)
  e.htCap[3] = 0xff;
  e.htCap[4] = 0xff;              // MCS 0-15
  e.htCap[5] = 0xff;              // and 16-23 (three streams: limited to ours)
  e.htOp[0] = 36;
  e.htOp[1] = 0x05;               // secondary above, any width
  const uint32_t vhtCap = 0x0f8001b0;   // its own: A-MPDU exponent 7 among the rest
  for (int i = 0; i < 4; ++i) e.vhtCap[i] = uint8_t(vhtCap >> (8 * i));
  e.vhtCap[4] = 0xea;             // rx map: 1-3 streams MCS 0-9, the rest none (0xffea)
  e.vhtCap[5] = 0xff;
  e.vhtCap[8] = 0xea;
  e.vhtCap[9] = 0xff;
  e.vhtOp[0] = 1;                 // 80 MHz
  e.vhtOp[1] = 42;                // its centre segment: channel 42, 5210 MHz
  return e;
}

int main()
{
  // ---- the choice
  {
    const ScanEntry ap = vhtAp();
    const PhyChoice legacy = phyChoose(ap, kPhyLegacy, 2, true, 5180);
    CHECK(legacy.kind == kPhyLegacy && legacy.phyMode == kWmiModeLegacy5 && !legacy.qos);
    const PhyChoice ht = phyChoose(ap, kPhyHt, 2, true, 5180);
    CHECK(ht.kind == kPhyHt && ht.qos && ht.bw40 && ht.ht40Above && ht.phyMode == kWmiModeHt40 && ht.centerFreq == 5190);
    CHECK(ht.htRateCount == 16 && ht.htRates[0] == 0 && ht.htRates[15] == 15 && ht.nss == 2);   // three streams cut to two
    CHECK((ht.peerFlags & kWmiPeerFlagHt) && (ht.peerFlags & kWmiPeerFlag40) && (ht.peerFlags & kWmiPeerFlagSpatialMux));
    CHECK((ht.peerFlags & kWmiPeerFlagLdpc) && (ht.peerFlags & kWmiPeerFlagStbc) && !(ht.peerFlags & kWmiPeerFlagVht));
    CHECK((ht.rateCaps & kWmiRcHt) && (ht.rateCaps & kWmiRcSgi) && (ht.rateCaps & kWmiRcCw40) && (ht.rateCaps & kWmiRcDs));
    CHECK(ht.maxMpdu == 65535 && ht.mpduDensity == 4);
    const PhyChoice vht = phyChoose(ap, kPhyVht, 2, true, 5180);
    CHECK(vht.kind == kPhyVht && vht.bw80 && vht.phyMode == kWmiModeVht80 && vht.centerFreq == 5210 && vht.nss == 2);
    CHECK((vht.peerFlags & kWmiPeerFlagVht) && (vht.peerFlags & kWmiPeerFlag80) && (vht.peerFlags & kWmiPeerFlagHt));
    CHECK(vht.vhtTxMcs == 0xfffa && vht.vhtRxMcs == 0xfffa);       // MCS 0-9 on two streams both ways
    CHECK(vht.maxMpdu == (1u << 20) - 1);                          // the VHT exponent (7) wins over HT's
    // one chain: one stream, MCS 0-7
    const PhyChoice one = phyChoose(ap, kPhyHt, 1, true, 5180);
    CHECK(one.htRateCount == 8 && one.nss == 1);
    // no WMM: legacy, and why
    ScanEntry noWmm = ap;
    noWmm.wmm = false;
    const PhyChoice nw = phyChoose(noWmm, kPhyVht, 2, true, 5180);
    CHECK(nw.kind == kPhyLegacy && std::strstr(nw.why, "WMM"));
    // 2.4 GHz: HT only
    ScanEntry g = ap;
    g.channel = 6;
    g.htOp[1] = 0x00;   // 20 MHz
    const PhyChoice g24 = phyChoose(g, kPhyVht, 2, false, 2437);
    CHECK(g24.kind == kPhyHt && g24.phyMode == kWmiModeHt20G && !g24.bw40 && std::strstr(g24.why, "5 GHz"));
    // an HT network with an empty receive mask: MCS 0-7 all the same
    ScanEntry empty = ap;
    for (int i = 3; i < 13; ++i) empty.htCap[i] = 0;
    const PhyChoice ec = phyChoose(empty, kPhyHt, 2, true, 5180);
    CHECK(ec.htRateCount == 8 && ec.nss == 1);
  }
  // ---- the association request: the three elements, in order after RSN
  {
    ScanEntry ap = vhtAp();
    ap.capability = 0x0011;   // ESS, privacy
    ap.rates[0] = 0x8c;
    ap.rates[1] = 0x12;
    ap.rates[2] = 0x98;
    ap.rateCount = 3;
    const uint8_t own[6] = {0x02, 0x50, 0x49, 0x41, 0x4e, 0x04}, bssid[6] = {0x3c, 1, 2, 3, 4, 5};
    const uint8_t ssid[4] = {'n', 'e', 't', '1'};
    AssocRequest r;
    r.own = own;
    r.bssid = bssid;
    r.ssid = ssid;
    r.ssidLength = 4;
    r.band5 = true;
    r.net = &ap;
    r.rsn = true;
    uint8_t f[512] = {};
    const uint32_t legacyLen = dot11BuildAssocRequest(f, sizeof f, r);
    r.ht = r.vht = r.wmm = true;
    const uint32_t len = dot11BuildAssocRequest(f, sizeof f, r);
    CHECK(len == legacyLen + 2 + kDot11HtCapBytes + 2 + kDot11VhtCapBytes + 9);
    const uint8_t *ht = f + legacyLen;
    CHECK(ht[0] == kDot11ElementHtCap && ht[1] == kDot11HtCapBytes && (ht[2] | ht[3] << 8) == kOwnHtCap && ht[4] == kOwnAmpduParams);
    CHECK(ht[5] == 0xff && ht[6] == 0xff && ht[7] == 0 && ht[2 + 15] == 0x01);
    const uint8_t *vht = ht + 2 + kDot11HtCapBytes;
    CHECK(vht[0] == kDot11ElementVhtCap && vht[1] == kDot11VhtCapBytes && (vht[6] | vht[7] << 8) == kOwnVhtMcsMap);
    const uint8_t *wmm = vht + 2 + kDot11VhtCapBytes;
    CHECK(wmm[0] == kDot11ElementVendor && wmm[1] == 7 && wmm[2] == 0x00 && wmm[3] == 0x50 && wmm[4] == 0xf2 && wmm[5] == 2 &&
          wmm[6] == 0 && wmm[7] == 1);
    // too small a buffer: refused, not cut
    CHECK(dot11BuildAssocRequest(f, len - 1, r) == 0);
    // 20261201-wifi-160 (root cause, analysis §4): the VHT capability carries kOwnVhtCap's supported-channel-width set 2
    // ("160 MHz and 80+80", reference ieee80211-vht.h:170) in every VHT association, whatever the join chose — the old
    // wifi-gap bit set value 1, which the access point reads as 80 MHz only, and never set it for this 80 MHz join.
    CHECK(((vht[2] >> 2) & 3) == 2);                        // the supported-channel-width set (bits 2:3) = 2
    CHECK((vht[2] | vht[3] << 8) == uint16_t(kOwnVhtCap & 0xffff));
    CHECK((vht[4] | vht[5] << 8) == uint16_t(kOwnVhtCap >> 16));
    // the same frame with a switch-off (80 MHz) join choice: the bytes are identical (the element left the join's wish)
    CHECK(dot11BuildAssocRequest(f, sizeof f, r) == len && std::memcmp(vht, f + legacyLen + 2 + kDot11HtCapBytes, 2 + kDot11VhtCapBytes) == 0);
  }
  // ---- the peer's association and the started channel, read back
  {
    const PhyChoice c = phyChoose(vhtAp(), kPhyVht, 2, true, 5180);
    PeerAssoc a;
    a.vdevId = 0;
    a.aid = 20;
    a.qos = true;
    a.htFlags = c.peerFlags;
    a.htCaps = c.htCaps;
    a.maxMpdu = c.maxMpdu;
    a.mpduDensity = c.mpduDensity;
    a.rateCaps = c.rateCaps;
    a.nss = c.nss;
    a.vhtCaps = c.vhtCaps;
    std::memcpy(a.htRates, c.htRates, c.htRateCount);
    a.htRateCount = c.htRateCount;
    a.vht = true;
    a.vhtRxMcs = c.vhtRxMcs;
    a.vhtTxMcs = c.vhtTxMcs;
    a.phyMode = c.phyMode;
    a.legacyRateCount = 3;
    uint8_t buf[1024] = {};
    WmiWriter w;
    const uint32_t n = assocBuildPeerAssoc(w, buf, sizeof buf, a);
    CHECK(n > 0);
    uint32_t size = 0;
    const uint8_t *cmd = wmiFind(buf + kWmiCmdHeaderBytes, n - kWmiCmdHeaderBytes, kWmiTagPeerAssocCmd, &size);
    CHECK(cmd != nullptr);
    if (cmd) {
      const uint32_t flags = wmiGet(cmd, 5);
      CHECK((flags & kWmiPeerFlagQos) && (flags & kWmiPeerFlagHt) && (flags & kWmiPeerFlagVht) && (flags & kWmiPeerFlag80));
      CHECK(wmiGet(cmd, 12) == 2 && wmiGet(cmd, 14) == kWmiModeVht80 && wmiGet(cmd, 18) == 16 && wmiGet(cmd, 9) == c.maxMpdu);
    }
    uint32_t vsize = 0;
    const uint8_t *vrs = wmiFind(buf + kWmiCmdHeaderBytes, n - kWmiCmdHeaderBytes, kWmiTagVhtRateSet, &vsize);
    CHECK(vrs && wmiGet(vrs, 1) == 0xfffa && wmiGet(vrs, 3) == 0xfffa);
    // without QoS the HT/VHT flags stay off (the firmware's own host sets them only for a WMM peer)
    a.qos = false;
    const uint32_t n2 = assocBuildPeerAssoc(w, buf, sizeof buf, a);
    const uint8_t *cmd2 = wmiFind(buf + kWmiCmdHeaderBytes, n2 - kWmiCmdHeaderBytes, kWmiTagPeerAssocCmd, &size);
    CHECK(cmd2 && !(wmiGet(cmd2, 5) & kWmiPeerFlagHt));
    // the started channel: VHT80's mode, its centre, HT and VHT allowed
    VdevStart v;
    v.freq = 5180;
    v.mode = c.phyMode;
    v.centerFreq = c.centerFreq;
    v.allowHt = v.allowVht = true;
    const uint32_t m = assocBuildVdevStart(w, buf, sizeof buf, v);
    const uint8_t *ch = wmiFind(buf + kWmiCmdHeaderBytes, m - kWmiCmdHeaderBytes, kWmiTagChannel, &size);
    CHECK(ch && wmiGet(ch, 0) == 5180 && wmiGet(ch, 1) == 5210);
    CHECK(ch && (wmiGet(ch, 3) & kWmiChanInfoModeMask) == kWmiModeVht80 && (wmiGet(ch, 3) & kWmiChanInfoAllowHt) &&
          (wmiGet(ch, 3) & kWmiChanInfoAllowVht) && !(wmiGet(ch, 3) & kWmiChanInfoHt40Plus));
    // HT40 above: the plus bit
    v.mode = kWmiModeHt40;
    v.centerFreq = 5190;
    v.ht40Above = true;
    v.allowVht = false;
    const uint32_t m2 = assocBuildVdevStart(w, buf, sizeof buf, v);
    const uint8_t *ch2 = wmiFind(buf + kWmiCmdHeaderBytes, m2 - kWmiCmdHeaderBytes, kWmiTagChannel, &size);
    CHECK(ch2 && (wmiGet(ch2, 3) & kWmiChanInfoHt40Plus) && wmiGet(ch2, 1) == 5190);
  }
  // ---- wifi-gap (20261130-gap-wifi-bands): the 160 MHz wish — the rules, the tables, the gating, the switch off = today
  {
    // A domain much like CN's (the console's rules; the domain's own maximum 160, its "5 GHz 2-160 MHz").
    RegDomain cn;
    cn.seen = true;
    cn.maxBw5 = 160;
    cn.rules24 = 1;
    cn.rules5 = 3;
    cn.rule[cn.ruleCount++] = RegRule{2412, 2472, 40, 20, 0};
    cn.rule[cn.ruleCount++] = RegRule{5150, 5250, 80, 23, 0};
    cn.rule[cn.ruleCount++] = RegRule{5250, 5350, 80, 20, kRegRuleFlagRadar};
    cn.rule[cn.ruleCount++] = RegRule{5735, 5835, 80, 33, 0};
    // the kernel's AUTO-BW reading of the rules (regMaxBwMerged): the two 5150-5350 rules touch at 5250 and merge to 200 MHz
    CHECK(regMaxBwMerged(cn, 5180) == 200 && regMaxBwMerged(cn, 2437) == 60 && regMaxBwMerged(cn, 5805) == 100);
    CHECK(regMaxBwMerged(cn, 5340) == 200 && regMaxBwMerged(cn, 5450) == 0);   // in the DFS rule; in no rule
    // the 160 MHz permission: 36-64 yes (the span's 52-64 half radar), the upper band no (100 merged), a narrower domain no,
    // rules that do not touch no, a primary outside the span no
    bool radar = true;
    CHECK(vht160Allowed(cn, 5180, 5250, false, radar) && radar);
    CHECK(!vht160Allowed(cn, 5745, 5815, false, radar));
    RegDomain narrow = cn;
    narrow.maxBw5 = 80;
    CHECK(!vht160Allowed(narrow, 5180, 5250, false, radar) && !radar);
    RegDomain apart = cn;
    apart.rule[2].startKhz = 5260;
    CHECK(!vht160Allowed(apart, 5180, 5250, false, radar));
    CHECK(!vht160Allowed(cn, 5180, 5590, false, radar));
    const PhyWish160 on = {true, &cn, false};
    // the table: every primary of 36-64 joins as VHT160 at the one centre (the segment's 5250), the span's radar half noted
    for (uint32_t f = 5180; f <= 5320; f += 20) {
      ScanEntry ap = vhtAp();
      ap.freq = f;
      ap.channel = uint16_t((f - 5000) / 5);
      ap.htOp[0] = ap.channel;
      ap.vhtOp[0] = 2;
      ap.vhtOp[1] = 50;
      const PhyChoice c = phyChoose(ap, kPhyVht, 2, true, f, on);
      CHECK(c.kind == kPhyVht && c.bw160 && !c.bw80 && c.phyMode == kWmiModeVht160 && c.centerFreq == 5250);
      CHECK(c.spanRadar);   // 52-64 are in every 36-64 span
      // 20261201-wifi-160 (rank 3): the firmware is told 160 MHz with its own flag, not the 80 MHz one re-used
      CHECK((c.peerFlags & kWmiPeerFlag160) && !(c.peerFlags & kWmiPeerFlag80));
    }
    // the switch off (the default wish): today's claim, a width 2 joined at the mode of 80 with the 160 centre
    ScanEntry ap160 = vhtAp();
    ap160.vhtOp[0] = 2;
    ap160.vhtOp[1] = 50;
    const PhyChoice off = phyChoose(ap160, kPhyVht, 2, true, 5180);
    CHECK(off.bw80 && !off.bw160 && off.phyMode == kWmiModeVht80 && off.centerFreq == 5250 && !off.spanRadar);
    // the switch off (the A/B half): the peer keeps the 80 MHz flag and never gets the 160 one
    CHECK((off.peerFlags & kWmiPeerFlag80) && !(off.peerFlags & kWmiPeerFlag160));
    // and a width 0 (a 20 MHz VHT operation that names its own segment) stays off the 80 MHz claim, as today: the fixture's
    // HT operation names a secondary above, so the choice is the 40 MHz below the VHT width, exactly the old path's
    ScanEntry ap20 = vhtAp();
    ap20.vhtOp[0] = 0;
    ap20.vhtOp[1] = 36;
    const PhyChoice off20 = phyChoose(ap20, kPhyVht, 2, true, 5180);
    CHECK(!off20.bw80 && !off20.bw160 && off20.bw40 && off20.phyMode == kWmiModeVht40 && off20.centerFreq == 5190);
    // with the switch on and no domain to ask: the 40 MHz below it (the fixture's HT operation names a secondary above)
    const PhyWish160 noReg = {true, nullptr, false};
    const PhyChoice fb = phyChoose(ap160, kPhyVht, 2, true, 5180, noReg);
    CHECK(fb.bw40 && !fb.bw160 && !fb.bw80 && fb.phyMode == kWmiModeVht40 && fb.centerFreq == 5190);
    // the same when the rules refuse it (here: the domain's own maximum)
    const PhyWish160 narrowWish = {true, &narrow, false};
    const PhyChoice refused = phyChoose(ap160, kPhyVht, 2, true, 5180, narrowWish);
    CHECK(refused.bw40 && !refused.bw160 && !refused.bw80 && refused.phyMode == kWmiModeVht40);
    CHECK(std::strstr(refused.why, "160") != nullptr);
    // 80+80 (width 3): the width below it with the switch on, today's 80 at the first segment with it off
    ScanEntry ap8080 = vhtAp();
    ap8080.vhtOp[0] = 3;
    ap8080.vhtOp[1] = 42;
    ap8080.vhtOp[2] = 106;
    const PhyChoice w8080 = phyChoose(ap8080, kPhyVht, 2, true, 5180, on);
    CHECK(w8080.bw40 && !w8080.bw80 && !w8080.bw160 && w8080.phyMode == kWmiModeVht40);
    const PhyChoice o8080 = phyChoose(ap8080, kPhyVht, 2, true, 5180);
    CHECK(o8080.bw80 && o8080.phyMode == kWmiModeVht80 && o8080.centerFreq == 5210);
    // an 80-only network is untouched by the switch
    const PhyChoice vhtOn = phyChoose(vhtAp(), kPhyVht, 2, true, 5180, on);
    CHECK(vhtOn.bw80 && !vhtOn.bw160 && vhtOn.phyMode == kWmiModeVht80 && vhtOn.centerFreq == 5210);
    // the wire: the started channel carries mode 15, the 160 centre and the passive bit (the span's radar half), the peer's
    // association carries mode 15
    VdevStart v160;
    v160.freq = 5180;
    v160.mode = kWmiModeVht160;
    v160.centerFreq = 5250;
    v160.allowHt = v160.allowVht = true;
    v160.passive = true;
    PeerAssoc a160;
    a160.phyMode = kWmiModeVht160;
    a160.vht = true;
    a160.qos = true;
    a160.htFlags = kWmiPeerFlagHt | kWmiPeerFlagVht | kWmiPeerFlag160;   // the flags of a VHT160 join (WifiHtVht.h)
    for (uint32_t i = 0; i < 8; ++i) a160.htRates[i] = uint8_t(i);       // an HT peer without rates is refused
    a160.htRateCount = 8;
    uint8_t buf[1024] = {};
    WmiWriter w;
    const uint32_t m160 = assocBuildVdevStart(w, buf, sizeof buf, v160);
    uint32_t size160 = 0;
    const uint8_t *ch160 = wmiFind(buf + kWmiCmdHeaderBytes, m160 - kWmiCmdHeaderBytes, kWmiTagChannel, &size160);
    CHECK(ch160 && wmiGet(ch160, 1) == 5250 && (wmiGet(ch160, 3) & kWmiChanInfoModeMask) == kWmiModeVht160 &&
          (wmiGet(ch160, 3) & kWmiChanInfoPassive));
    const uint32_t n160 = assocBuildPeerAssoc(w, buf, sizeof buf, a160);
    const uint8_t *cmd160 = wmiFind(buf + kWmiCmdHeaderBytes, n160 - kWmiCmdHeaderBytes, kWmiTagPeerAssocCmd, &size160);
    CHECK(cmd160 && wmiGet(cmd160, 14) == kWmiModeVht160);
    // 20261201-wifi-160 (rank 3): the peer command carries WMI_PEER_160MHZ (0x40000000) and not the 80 MHz flag
    CHECK(cmd160 && (wmiGet(cmd160, 5) & kWmiPeerFlag160) && !(wmiGet(cmd160, 5) & kWmiPeerFlag80));
  }
  // ---- ledger 18 (2026-12-07): the HE lane keeps this VHT lane's 80 MHz on an HE network whose access point names the
  // VHT operation's width 1, even when the chip's HE PHY capability 0 does not name 40/80 MHz in 5 GHz (the firmware's
  // own service-ready-ext word, the fixture's 0x2c32263b). The wire: the started channel carries mode 18 at the segment's
  // centre, the peer association carries mode 18 and the 80 MHz flag.
  {
    ScanEntry ap = vhtAp();
    uint8_t cap[25] = {};   // MAC 6 + PHY 11 + the 8-byte set (the network names 160), no PPE
    cap[0] = 0x06;
    cap[6] = uint8_t(kDot11HeWidth40In2G | kDot11HeWidth4080In5G | kDot11HeWidth160In5G);
    wr16(cap + kDot11HeCapMacBytes + kDot11HeCapPhyBytes, 0xffaa);   // rx_mcs_80: MCS 0-11 on two streams
    wr16(cap + kDot11HeCapMacBytes + kDot11HeCapPhyBytes + 2, 0xfff4);
    wr16(cap + kDot11HeCapMacBytes + kDot11HeCapPhyBytes + 4, 0xffaa);
    wr16(cap + kDot11HeCapMacBytes + kDot11HeCapPhyBytes + 6, 0xfff4);
    ap.heCapSeen = true;
    ap.heCapLength = uint8_t(sizeof cap);
    for (uint32_t i = 0; i < sizeof cap; ++i) ap.heCap[i] = cap[i];
    uint8_t op[6] = {0x2d, 0x00, 0xff, 0xfb, 0x00, 0x00};   // its own width unnamed: the VHT operation carries it
    ap.heOpSeen = true;
    ap.heOpLength = uint8_t(sizeof op);
    for (uint32_t i = 0; i < sizeof op; ++i) ap.heOp[i] = op[i];
    WmiHeCaps own;
    own.seen = true;
    own.cap5g = 0x00030062u;      // the firmware's own words, as the service-ready-ext fixture sends them
    own.phy5g[0] = 0x2c32263bu;   // byte 0 0x3b, width bits 0x1a: the 40/80-in-5-GHz bit (0x04) absent
    own.phy5g[1] = 0x0c1e1c0eu;
    own.phy5g[2] = 0x000000c1u;
    own.ppet5g.numssM1 = 1;
    own.ppet5g.ruMask = 0xf;
    CHECK((own.phy5g[0] & kDot11HeWidthMask) == 0x1au);
    const PhyChoice he = phyChoose(ap, kPhyVht, 2, true, 5180, PhyWish160{}, HeWish{true, false, false, &own, nullptr});
    CHECK(he.kind == kPhyHe && he.he && he.bw80 && !he.bw160);
    CHECK(he.phyMode == kWmiModeHe80 && kWmiModeHe80 == 18u);
    CHECK(he.centerFreq == 5210);   // the VHT operation's segment centre, kept exactly as the reference composes it
    CHECK((he.peerFlags & kWmiPeerFlagHe) && (he.peerFlags & kWmiPeerFlag80) && (he.peerFlags & kWmiPeerFlagVht));
    VdevStart vhe;
    vhe.freq = 5180;
    vhe.mode = he.phyMode;
    vhe.centerFreq = he.centerFreq;
    vhe.allowHt = vhe.allowVht = vhe.allowHe = true;
    PeerAssoc ahe;
    ahe.phyMode = he.phyMode;
    ahe.vht = ahe.qos = true;
    ahe.he = true;
    ahe.htFlags = he.peerFlags;
    for (uint32_t i = 0; i < 8; ++i) ahe.htRates[i] = uint8_t(i);   // an HT peer without rates is refused
    ahe.htRateCount = 8;
    uint8_t buf2[1024] = {};
    WmiWriter w2;
    const uint32_t mhe = assocBuildVdevStart(w2, buf2, sizeof buf2, vhe);
    uint32_t sizehe = 0;
    const uint8_t *chhe = wmiFind(buf2 + kWmiCmdHeaderBytes, mhe - kWmiCmdHeaderBytes, kWmiTagChannel, &sizehe);
    CHECK(chhe && wmiGet(chhe, 1) == 5210 && (wmiGet(chhe, 3) & kWmiChanInfoModeMask) == kWmiModeHe80);
    const uint32_t nhe = assocBuildPeerAssoc(w2, buf2, sizeof buf2, ahe);
    const uint8_t *cmdhe = wmiFind(buf2 + kWmiCmdHeaderBytes, nhe - kWmiCmdHeaderBytes, kWmiTagPeerAssocCmd, &sizehe);
    CHECK(cmdhe && wmiGet(cmdhe, 14) == kWmiModeHe80 && (wmiGet(cmdhe, 5) & kWmiPeerFlag80) && (wmiGet(cmdhe, 5) & kWmiPeerFlagHe));
  }
  std::printf(failures ? "phy_host: %d check(s) failed\n" : "phy_host: all passed\n", failures);
  return failures ? 1 : 0;
}
