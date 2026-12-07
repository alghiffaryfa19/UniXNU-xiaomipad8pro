// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host test of PianoWifi's opt-in HE lane (wifi6-he, piano-wifi-he=1 / machdep.piano_wifi_he, default 0). What it holds the
// code to:
//   the constants: the firmware's HE modes 16-23, the peer flag 0x400, the HE rate-set tag 0x285 (the count the reference's
//             own enum gives between the VHT rate set and it), allow_he bit 17, the 802.11ax element 255 extension identifiers
//             35/36, the service-ready-ext event's HE words (12 and 18, behind its ten-word PPE block) and the MAC/PHY
//             capabilities entry's fields at their places;
//   the parse: the service-ready-ext event's own structure and the MAC/PHY capabilities array into WmiHeCaps (a short or
//             missing structure reads as no HE), a beacon's HE capability and operation extension elements into a ScanEntry
//             (a body too short is not believed), and the list merge keeping the newest frame's elements;
//   the choice: with the switch off (or the chip words missing, or the network without HE elements) exactly the VHT lane's
//             choice — the same kind, mode, flags, no HE words anywhere; with it on an HE network of 5 GHz: kind HE, mode
//             HE80 at the segment's centre (the HE operation's parameters masked to 24 bits as the peer's heOps), the MCS
//             maps the intersection of the network's and this station's, HE160 only where the domain's rules allow the span
//             (vht160Allowed), and the association request's capability element masked as the reference masks a station's
//             (the width set without 80+80, TWT ask, the sound dimensions of this radio's chains);
//   the wire: the association request's element 255 byte for byte (with and without PPE), the peer association's HE words
//             30-39, its PPE block at 20-29 and its HE rate sets as array entries of tag 0x285 (receive map first), all of it
//             byte-identical to today's empty arrays when the lane is off; the channel list's information words with and
//             without allow_he; Apple80211 GET 570 answered only while an HE association is up (the old answer otherwise);
//   the faults: an AP without HE (the VHT lane stands), a refused 160 (the 40 MHz below it), PPE packed and read back.
//   c++ -std=c++20 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -I.. he_host.cpp -o /tmp/he_host && /tmp/he_host
#include "WifiSta.h"
#include "WifiApple80211.h"
#include <cstdio>
#include <cstring>
#include <vector>

using namespace pianowifi;
using namespace pianowifi::phydetail;
namespace apple = pianowifi::a80211;
static int failures;
#define CHECK(c) do { if (!(c)) { std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++failures; } } while (0)

static uint32_t rd32(const uint8_t *at)
{
  uint32_t v = 0;
  for (unsigned i = 0; i < 4; ++i) v |= uint32_t(at[i]) << (8 * i);
  return v;
}
static void wr32(uint8_t *at, uint32_t v)
{
  for (unsigned i = 0; i < 4; ++i) at[i] = uint8_t(v >> (8 * i));
}
static void wr16(uint8_t *at, uint32_t v)
{
  at[0] = uint8_t(v);
  at[1] = uint8_t(v >> 8);
}
static void putTlv(uint8_t *at, uint32_t tag, uint32_t bytes)
{
  wr32(at, ((bytes + 3u) & ~3u) | (tag & 0xffffu) << kWmiTlvTagShift);   // the length in the low half, the tag in the high one
}

// ============================================================================================================ the constants
static void testConstants()
{
  CHECK(kWmiModeHe20 == 16 && kWmiModeHe40 == 17 && kWmiModeHe80 == 18 && kWmiModeHe80p80 == 19 && kWmiModeHe160 == 20 &&
        kWmiModeHe20G == 21 && kWmiModeHe40G == 22 && kWmiModeHe80G == 23);
  CHECK(kWmiPeerFlagHe == 0x400);
  CHECK(kWmiTagHeRateSet == 0x285);
  CHECK(kWmiTagMacPhyCapabilities == 0x210);
  CHECK(kWmiChanInfoAllowHe == (1u << 17));
  CHECK(kDot11ElementExtension == 255 && kDot11ExtIdHeCap == 35 && kDot11ExtIdHeOperation == 36);
  CHECK(kDot11HeCapMacBytes == 6 && kDot11HeCapPhyBytes == 11 && kDot11HeMcsNssBytes == 4);
  CHECK(kDot11HeCapMinBytes == 21 && kDot11HeMcsNssMaxBytes == 12 && kDot11HeAdvMcsMaxBytes == 8);
  CHECK(kWmiPeerAssocWords == 61);
  CHECK(kWmiPeerAssocHeCapInfoAt == 30 && kWmiPeerAssocHeOpsAt == 31 && kWmiPeerAssocHeCapPhyAt == 32 &&
        kWmiPeerAssocHeMcsAt == 35 && kWmiPeerAssocHeCapInfoExtAt == 36 && kWmiPeerAssocHeCapInfoInternalAt == 37 &&
        kWmiPeerAssocMinDataRateAt == 38 && kWmiPeerAssocHeCaps6GhzAt == 39);
  CHECK(kWmiSvcRdyExtWords == 19 && kWmiSvcRdyExtHeCapAt == 12 && kWmiSvcRdyExtHeCapExtAt == 18);
  CHECK(kWmiMacPhyCapsWords == 59 && kWmiMacPhyHeCap2gAt == 10 && kWmiMacPhyHeMcs2gAt == 11 && kWmiMacPhyHeCap5gAt == 18 &&
        kWmiMacPhyHeMcs5gAt == 19 && kWmiMacPhyHeCapPhy2gAt == 22 && kWmiMacPhyHeCapPhy5gAt == 25 &&
        kWmiMacPhyHePpet2gAt == 28 && kWmiMacPhyHePpet5gAt == 38 && kWmiMacPhyHeCap2gExtAt == 50 &&
        kWmiMacPhyHeCap5gExtAt == 51 && kWmiMacPhyHeCapInternalAt == 52);
  CHECK(kPhyHe == 3);
}

// ==================================================================================================== the own capability
// The service-ready-ext event as this firmware sends it every boot: its own structure (tag 0x1ac, the two default words,
// the ten-word PPE block, then the HE words at 12 and 18), then the MAC/PHY capabilities array (tag 0x210, 59 words).
static constexpr uint32_t kExtEventTag = 0x1ac, kMacPhyTag = kWmiTagMacPhyCapabilities;

struct ExtEvent {
  std::vector<uint8_t> payload;
  ExtEvent()
  {
    // the event's own structure, 19 words
    std::vector<uint8_t> ev(4 + 19 * 4, 0);
    putTlv(ev.data(), kExtEventTag, 19 * 4);
    wr32(ev.data() + 4, 0x11111111);                    // the concurrent-scan defaults
    wr32(ev.data() + 4 + 4 * 1, 0x22222222);            // the firmware-mode defaults
    wr32(ev.data() + 4 + 4 * kWmiSvcRdyExtHeCapAt, 0x00030062);   // he_cap_info
    wr32(ev.data() + 4 + 4 * kWmiSvcRdyExtHeCapExtAt, 0x00000009);   // he_cap_info_ext
    // the MAC/PHY capabilities entry, 59 words
    std::vector<uint8_t> caps(4 + 59 * 4, 0);
    putTlv(caps.data(), kMacPhyTag, 59 * 4);
    auto put = [&](uint32_t word, uint32_t v) { wr32(caps.data() + 4 + 4 * word, v); };
    put(kWmiMacPhyHeCap2gAt, 0x00010011);
    put(kWmiMacPhyHeMcs2gAt, 0xfffa);
    put(kWmiMacPhyHeCap5gAt, 0x00030062);
    put(kWmiMacPhyHeMcs5gAt, 0xfffc);
    put(kWmiMacPhyHeCapPhy2gAt, 0x2c32263a);
    put(kWmiMacPhyHeCapPhy2gAt + 1, 0x0c0e140c);
    put(kWmiMacPhyHeCapPhy2gAt + 2, 0x000000c0);
    put(kWmiMacPhyHeCapPhy5gAt, 0x2c32263b);
    put(kWmiMacPhyHeCapPhy5gAt + 1, 0x0c1e1c0e);
    put(kWmiMacPhyHeCapPhy5gAt + 2, 0x000000c1);
    put(kWmiMacPhyHePpet2gAt, 1);                       // NSS - 1
    put(kWmiMacPhyHePpet2gAt + 1, 0x0000000f);          // the RU mask
    put(kWmiMacPhyHePpet2gAt + 2, 0x492492);
    put(kWmiMacPhyHePpet5gAt, 1);
    put(kWmiMacPhyHePpet5gAt + 1, 0x0000000f);
    put(kWmiMacPhyHePpet5gAt + 2, 0x492492);
    put(kWmiMacPhyHeCap2gExtAt, 0x00000005);
    put(kWmiMacPhyHeCap5gExtAt, 0x00000009);
    put(kWmiMacPhyHeCapInternalAt, 0x000000aa);
    payload.insert(payload.end(), ev.begin(), ev.end());
    payload.insert(payload.end(), caps.begin(), caps.end());
  }
};

static void testHeCapsParse()
{
  ExtEvent ev;
  WmiHeCaps he;
  CHECK(wmiParseHeCaps(he, ev.payload.data(), uint32_t(ev.payload.size())));
  CHECK(he.seen);
  CHECK(he.eventCap == 0x00030062 && he.eventCapExt == 0x00000009);
  CHECK(he.cap2g == 0x00010011 && he.suppMcs2g == 0xfffa);
  CHECK(he.cap5g == 0x00030062 && he.suppMcs5g == 0xfffc);
  CHECK(he.phy2g[0] == 0x2c32263a && he.phy2g[1] == 0x0c0e140c && he.phy2g[2] == 0x000000c0);
  CHECK(he.phy5g[0] == 0x2c32263b && he.phy5g[1] == 0x0c1e1c0e && he.phy5g[2] == 0x000000c1);
  CHECK(he.ppet2g.numssM1 == 1 && he.ppet2g.ruMask == 0xf && he.ppet2g.word[0] == 0x492492u);
  CHECK(he.ppet5g.numssM1 == 1 && he.ppet5g.ruMask == 0xf && he.ppet5g.word[0] == 0x492492u);
  CHECK(he.cap2gExt == 0x00000005 && he.cap5gExt == 0x00000009 && he.capInternal == 0x000000aa);
  // a short entry (or the whole array missing) is no HE: the lane stays off
  {
    std::vector<uint8_t> shortCaps(ev.payload);
    shortCaps.resize(shortCaps.size() - 4);   // one word short of the 59
    WmiHeCaps cut;
    CHECK(!wmiParseHeCaps(cut, shortCaps.data(), uint32_t(shortCaps.size())) && !cut.seen);
  }
  {
    std::vector<uint8_t> noCaps(ev.payload.begin(), ev.payload.begin() + 4 + 19 * 4);   // the ext event alone
    WmiHeCaps none;
    CHECK(!wmiParseHeCaps(none, noCaps.data(), uint32_t(noCaps.size())) && !none.seen);
    CHECK(none.eventCap == 0x00030062 && none.eventCapExt == 0x00000009);   // the words themselves were read
  }
  WmiHeCaps nothing;
  CHECK(!wmiParseHeCaps(nothing, nullptr, 0));
}

// ==================================================================================================== the beacon's elements
// A beacon frame (the 24-byte header, the 12 fixed bytes) whose element walk carries HT, VHT and the two HE extension
// elements; the PPE bytes ride the capability element so the peer's thresholds come out of the same body.
static constexpr uint32_t kDot11HeaderBytesC = 24, kBeaconFixed = 12;

static std::vector<uint8_t> beaconWithHe(const uint8_t *heCapBody, uint32_t heCapBytes, const uint8_t *heOpBody,
                                         uint32_t heOpBytes)
{
  std::vector<uint8_t> f(kDot11HeaderBytesC + kBeaconFixed, 0);
  f[0] = 0x80;   // a beacon
  for (unsigned i = 0; i < 6; ++i) f[16 + i] = uint8_t(0x02 + i);   // the third address is the network's
  wr32(f.data() + kDot11HeaderBytesC + 8, 100);   // the beacon interval in the fixed fields
  f[kDot11HeaderBytesC + 10] = 0x11;              // ESS and privacy
  auto ie = [&](uint32_t id, const uint8_t *body, uint32_t bytes) {
    f.push_back(uint8_t(id));
    f.push_back(uint8_t(bytes));
    f.insert(f.end(), body, body + bytes);
  };
  auto extIe = [&](uint32_t extId, const uint8_t *payload, uint32_t bytes) {
    f.push_back(uint8_t(kDot11ElementExtension));
    f.push_back(uint8_t(bytes + 1));
    f.push_back(uint8_t(extId));   // the body's first byte names the extension
    f.insert(f.end(), payload, payload + bytes);
  };
  const uint8_t wmm[7] = {0x00, 0x50, 0xf2, 0x02, 0x00, 0x01, 0x00};
  ie(kDot11ElementVendor, wmm, sizeof wmm);
  if (heCapBody) extIe(kDot11ExtIdHeCap, heCapBody, heCapBytes);
  if (heOpBody) extIe(kDot11ExtIdHeOperation, heOpBody, heOpBytes);
  return f;
}

static void testBeaconHeParse()
{
  // the network's capability body: MAC (TWT responder and asker set), PHY (every width bit, PPE present), MCS 0-11 on two
  // streams of the 80 MHz pair, PPE for two streams and four RUs
  uint8_t cap[32] = {};                            // 6 + 11 + 8 (160 named) + 7 of PPE
  cap[0] = 0x06;                                  // TWT_RES | TWT_REQ
  cap[6] = kDot11HeWidth40In2G | kDot11HeWidth4080In5G | kDot11HeWidth160In5G;   // no 80+80 (the set is then 8 bytes)
  cap[12] = kDot11HePhyCap6PpePresent;            // PHY capability 6's PPE bit
  wr16(cap + kDot11HeCapMacBytes + kDot11HeCapPhyBytes, 0xffaa);        // rx_mcs_80
  wr16(cap + kDot11HeCapMacBytes + kDot11HeCapPhyBytes + 2, 0xfff4);    // tx_mcs_80
  wr16(cap + kDot11HeCapMacBytes + kDot11HeCapPhyBytes + 4, 0xffaa);    // rx_mcs_160
  wr16(cap + kDot11HeCapMacBytes + kDot11HeCapPhyBytes + 6, 0xfff4);    // tx_mcs_160
  // the PPE bytes behind the set: the header of two streams and four RUs, then the packed thresholds (whatever their bits)
  const uint32_t capPpeAt = kDot11HeCapMacBytes + kDot11HeCapPhyBytes + 8;
  cap[capPpeAt] = uint8_t(1 & kDot11HePpeNssMask) | uint8_t((0xf << kDot11HePpeRuShift) & kDot11HePpeRuMask);
  for (unsigned i = 1; i < 7; ++i) cap[capPpeAt + i] = uint8_t(i * 0x12);
  uint8_t op[11] = {};
  wr32(op, (0x30u << 24) | (1u << 14) | 0x2du);   // the BSS colour's top byte, the VHT-operation bit, the parameters
  wr32(op + 4, 0xfffb);                           // the basic MCS-NSS set
  op[6] = 1;                                      // the VHT-operation information: width 1
  op[7] = 38;                                     // the 80 MHz segment's centre
  const std::vector<uint8_t> f = beaconWithHe(cap, sizeof cap, op, sizeof op);
  bool isProbe = true;
  ScanEntry e;
  CHECK(wmiParseBeacon(e, f.data(), uint32_t(f.size()), isProbe) && !isProbe);
  CHECK(e.heCapSeen && e.heCapLength == sizeof cap);
  CHECK(std::memcmp(e.heCap, cap, sizeof cap) == 0);
  CHECK(e.heOpSeen && e.heOpLength == sizeof op && std::memcmp(e.heOp, op, sizeof op) == 0);
  CHECK(rd32(e.heOp) == rd32(op));   // the parameters word as it came (the width read below takes bit 14)
  // a capability body without its MCS set is not believed; a six-byte operation is
  {
    const std::vector<uint8_t> shortCap = beaconWithHe(cap, kDot11HeCapMinBytes - 1, op, 7);   // 7: identifier-less body of 6
    ScanEntry s;
    CHECK(wmiParseBeacon(s, shortCap.data(), uint32_t(shortCap.size()), isProbe));
    CHECK(!s.heCapSeen);
    CHECK(s.heOpSeen && s.heOpLength == 7);   // the body after the identifier (6 believed, 7 carried)
  }
  // the newest frame's elements stand in the list
  {
    ScanList list;
    WmiMgmtRx rx;
    rx.frame = f.data();
    rx.bytes = uint32_t(f.size());
    rx.channel = 36;
    rx.signalDbm = -40;
    ScanEntry *added = scanAdd(list, rx);
    CHECK(added && added->heCapSeen && added->heOpSeen);
    CHECK(added->heCapLength == sizeof cap && added->heOpLength == sizeof op);
    // a later frame without the elements keeps them (the newest frame's elements stand, and what it lacks is not taken away)
    std::vector<uint8_t> bare = beaconWithHe(nullptr, 0, nullptr, 0);
    rx.frame = bare.data();
    rx.bytes = uint32_t(bare.size());
    ScanEntry *again = scanAdd(list, rx);
    CHECK(again && again->heCapSeen && again->heOpSeen);
  }
}

// ============================================================================================================== the choice
// The network of the choice tests: HT (both elements, WMM), VHT (both, width 1 at segment 36), and — when `he` — the two HE
// extension elements of the parse test's network.
static ScanEntry vhtNetwork(const uint8_t *heCapBody = nullptr, uint32_t heCapBytes = 0, const uint8_t *heOpBody = nullptr,
                            uint32_t heOpBytes = 0)
{
  ScanEntry n;
  n.freq = 5180;
  n.channel = 36;
  n.wmm = true;
  n.htCapSeen = n.htOpSeen = n.vhtCapSeen = n.vhtOpSeen = true;
  n.htCap[0] = 0x63; n.htCap[1] = 0x00;              // LDPC, 40 MHz, both short guard intervals
  n.htOp[0] = 36;
  n.htOp[1] = 0x04;                                  // no secondary channel
  n.vhtCap[0] = 0x32;                                // some capability bits
  n.vhtOp[0] = 1;                                    // width 1: 80 MHz
  n.vhtOp[1] = 42;                                   // segment 0: channel 42's centre (5210 MHz)
  n.rateCount = 0;
  if (heCapBody) {
    n.heCapSeen = true;
    n.heCapLength = uint8_t(heCapBytes);
    for (uint32_t i = 0; i < heCapBytes; ++i) n.heCap[i] = heCapBody[i];
  }
  if (heOpBody) {
    n.heOpSeen = true;
    n.heOpLength = uint8_t(heOpBytes);
    for (uint32_t i = 0; i < heOpBytes; ++i) n.heOp[i] = heOpBody[i];
  }
  return n;
}

// The chip's own HE words as the parse test's event carried them (5 GHz): MAC word, its extension, three PHY words with the
// width set whole, PPE present, and PPE thresholds of two streams and four RUs.
static WmiHeCaps ownCaps()
{
  ExtEvent ev;
  WmiHeCaps he;
  (void)wmiParseHeCaps(he, ev.payload.data(), uint32_t(ev.payload.size()));
  // the MAC capability's first byte names TWT (the lane masks the responder out and the asker in), the PHY capability's
  // first byte the width set: every bit but 80+80 (the lane masks 80+80 again), 160 named; PHY capability 6 says PPE.
  he.cap5g = (he.cap5g & ~0xffu) | 0x06u;
  he.phy5g[0] = 0x2c32263b | 0x1eu;
  he.phy5g[1] = 0x0c1e1c0e | (uint32_t(kDot11HePhyCap6PpePresent) << 16);   // PHY capability 6's PPE bit in byte 6
  return he;
}

static void testPhyChooseOff()
{
  // the switch off (the default): the choice is exactly the VHT lane's, whatever the network and the chip say
  const ScanEntry n = vhtNetwork();
  const WmiHeCaps own = ownCaps();
  const PhyChoice heOff = phyChoose(n, kPhyVht, 2, true, n.freq, PhyWish160{}, HeWish{});
  const PhyChoice plain = phyChoose(n, kPhyVht, 2, true, n.freq);
  CHECK(heOff.kind == plain.kind && heOff.phyMode == plain.phyMode && heOff.peerFlags == plain.peerFlags);
  CHECK(heOff.kind == kPhyVht && heOff.phyMode == kWmiModeVht80);
  CHECK(!(heOff.peerFlags & kWmiPeerFlagHe) && !heOff.he && heOff.heMcsCount == 0);
  // the flag on but the chip's words missing (or unseen): the same VHT lane
  const PhyChoice noOwn = phyChoose(n, kPhyVht, 2, true, n.freq, PhyWish160{}, HeWish{true, false, false, nullptr, nullptr});
  CHECK(noOwn.kind == kPhyVht && !noOwn.he);
  // the flag on, the chip's words in, but the network without HE elements: the VHT lane stands
  const PhyChoice noAp = phyChoose(n, kPhyVht, 2, true, n.freq, PhyWish160{}, HeWish{true, false, false, &own, nullptr});
  CHECK(noAp.kind == kPhyVht && !noAp.he && noAp.phyMode == kWmiModeVht80);
  // a HT or legacy wish is never upgraded
  const ScanEntry he = vhtNetwork();
  const PhyChoice htWish = phyChoose(he, kPhyHt, 2, true, he.freq, PhyWish160{}, HeWish{true, false, false, &own, nullptr});
  CHECK(htWish.kind == kPhyHt && !htWish.he);
}

static void testPhyChooseHe()
{
  uint8_t cap[32] = {};                            // 6 + 11 + 8 + 7 of PPE (the AP names 160, no 80+80)
  cap[0] = 0x06;                                            // the AP's TWT bits
  cap[6] = uint8_t(kDot11HeWidth40In2G | kDot11HeWidth4080In5G | kDot11HeWidth160In5G);
  cap[12] = kDot11HePhyCap6PpePresent;                      // PHY capability 6's PPE bit (byte 6 of the body)
  wr16(cap + kDot11HeCapMacBytes + kDot11HeCapPhyBytes, 0xffaa);   // rx_mcs_80: 0-11 on two streams
  wr16(cap + kDot11HeCapMacBytes + kDot11HeCapPhyBytes + 2, 0xfff4);   // tx_mcs_80: 0-7 then 0-9
  wr16(cap + kDot11HeCapMacBytes + kDot11HeCapPhyBytes + 4, 0xffaa);   // rx_mcs_160
  wr16(cap + kDot11HeCapMacBytes + kDot11HeCapPhyBytes + 6, 0xfff4);   // tx_mcs_160
  const uint32_t ppeAt = kDot11HeCapMacBytes + kDot11HeCapPhyBytes + 8;
  cap[ppeAt] = uint8_t(1) | uint8_t(0xf << kDot11HePpeRuShift);
  for (unsigned i = 1; i < 7; ++i) cap[ppeAt + i] = uint8_t(i * 0x12);
  uint8_t op[11] = {};
  wr32(op, (0x30u << 24) | 0x2du);                          // the BSS colour rides the top byte
  op[6] = 0;
  op[7] = 0;
  const ScanEntry n = vhtNetwork(cap, sizeof cap, op, sizeof op);
  const WmiHeCaps own = ownCaps();
  const PhyChoice c = phyChoose(n, kPhyVht, 2, true, n.freq, PhyWish160{}, HeWish{true, false, false, &own, nullptr});
  CHECK(c.kind == kPhyHe && c.he);
  CHECK(c.phyMode == kWmiModeHe80 && c.bw80 && !c.bw160 && c.centerFreq == 5000 + 5 * 42);
  CHECK((c.peerFlags & kWmiPeerFlagHe) && (c.peerFlags & kWmiPeerFlag80));
  CHECK(c.nss == 2);
  // the peer's words: the MAC and PHY capabilities as the frame carried them, the operation's low 24 bits (the colour's top
  // byte gone), the rate sets of the 80 MHz pair
  CHECK(c.heCapInfo == rd32(cap) && c.heCapInfoExt == uint32_t(cap[4] | cap[5] << 8));   // the MAC extension: 16 bits only
  CHECK(c.heCapPhy[0] == rd32(cap + 6) && c.heCapPhy[1] == rd32(cap + 10) && c.heCapPhy[2] == (rd32(cap + 14) & 0x00ffffffu));
  CHECK(c.heOps == (rd32(op) & 0xffffffu));
  CHECK(c.heMcsCount == 1);
  CHECK(c.heMcsRx[0] == 0xfffa);   // the network's 0xffaa cut to this station's two chains (its third stream goes)
  CHECK(c.heMcsTx[0] == 0xfff4);   // and the transmit side's
  // our own advertisement: TWT ask, the width set without 80+80, the sound dimensions of two chains, the MCS maps of the
  // intersection, and the PPE bytes of the chip's own thresholds
  CHECK(c.heAdvMac[0] == 0x02 && c.heAdvMac[1] == uint8_t(own.cap5g >> 8));
  CHECK((c.heAdvPhy[0] & kDot11HeWidthMask) == (kDot11HeWidth40In2G | kDot11HeWidth4080In5G | kDot11HeWidth160In5G));
  CHECK(!(c.heAdvPhy[0] & kDot11HeWidth80p80In5G));
  CHECK((c.heAdvPhy[5] & kDot11HePhyCap5SndDimMask) == 1);
  CHECK(c.heAdvMcsBytes == 8);   // our masked width set keeps the 160 bit, so our set is 8 bytes
  CHECK(c.heAdvMcs[0] == 0xfa && c.heAdvMcs[1] == 0xff);   // our own map under 80 MHz (0-11 on two chains)
  CHECK(c.heAdvMcs[4] == 0xfa && c.heAdvMcs[5] == 0xff);   // and the 160 pair, kept
  CHECK(c.heAdvPpeBytes >= 1);
  // the PPE round trip: the chip's words packed into the IE bytes read back into words
  const WmiHePpe back = hePpeUnpack(c.heAdvPpe, c.heAdvPpeBytes);
  CHECK(back.numssM1 == own.ppet5g.numssM1 && back.ruMask == own.ppet5g.ruMask);
  CHECK(back.word[0] == own.ppet5g.word[0]);
  // the peer's PPE out of its capability element (its own header and thresholds)
  CHECK(c.hePeerPpe.numssM1 == 1 && c.hePeerPpe.ruMask == 0xf);
  // without the VHT operation element the width comes from the HE operation's VHT-operation information
  ScanEntry noVhtOp = n;
  noVhtOp.vhtOpSeen = false;
  noVhtOp.vhtOp[1] = 0;
  uint8_t op2[11] = {};
  wr32(op2, (1u << 14) | 0x2du);
  op2[6] = 1;
  op2[7] = 42;
  noVhtOp.heOpLength = sizeof op2;
  for (unsigned i = 0; i < sizeof op2; ++i) noVhtOp.heOp[i] = op2[i];
  const PhyChoice fromHeOp = phyChoose(noVhtOp, kPhyVht, 2, true, noVhtOp.freq, PhyWish160{},
                                       HeWish{true, false, false, &own, nullptr});
  CHECK(fromHeOp.kind == kPhyHe && fromHeOp.bw80 && fromHeOp.centerFreq == 5000 + 5 * 42);
}

static void testPhyChooseHe160()
{
  uint8_t cap[25] = {};   // 6 + 11 + 8 (the AP names 160), no PPE
  cap[6] = uint8_t(kDot11HeWidth40In2G | kDot11HeWidth4080In5G | kDot11HeWidth160In5G);
  wr16(cap + kDot11HeCapMacBytes + kDot11HeCapPhyBytes, 0xffaa);
  wr16(cap + kDot11HeCapMacBytes + kDot11HeCapPhyBytes + 2, 0xfff4);
  wr16(cap + kDot11HeCapMacBytes + kDot11HeCapPhyBytes + 4, 0xffaa);   // rx_mcs_160
  wr16(cap + kDot11HeCapMacBytes + kDot11HeCapPhyBytes + 6, 0xfff4);   // tx_mcs_160
  uint8_t op[11] = {};
  wr32(op, 0x2du);
  ScanEntry n = vhtNetwork(cap, sizeof cap, op, sizeof op);
  n.vhtOp[0] = 2;                      // the VHT operation says 160 MHz
  n.vhtOp[1] = 50;                     // segment 0: the 160 MHz centre at 5250 MHz
  const WmiHeCaps own = ownCaps();
  // the domain that allows the span: 5150-5350 in two touching rules of 160 each (the CN AUTO-BW reading)
  RegDomain reg;
  reg.seen = true;
  reg.maxBw5 = 160;
  reg.rules5 = 2;
  reg.rule[0].startKhz = 5150; reg.rule[0].endKhz = 5250; reg.rule[0].maxBwMhz = 160; reg.rule[0].powerDbm = 20;
  reg.rule[1].startKhz = 5250; reg.rule[1].endKhz = 5350; reg.rule[1].maxBwMhz = 160; reg.rule[1].powerDbm = 20;
  reg.ruleCount = 2;
  const PhyChoice ok = phyChoose(n, kPhyVht, 2, true, n.freq, PhyWish160{}, HeWish{true, false, true, &own, &reg});
  CHECK(ok.kind == kPhyHe && ok.bw160 && ok.phyMode == kWmiModeHe160 && ok.centerFreq == 5000 + 5 * 50);
  CHECK(ok.heMcsCount == 2);
  CHECK(ok.heMcsRx[1] == 0xfffa && ok.heMcsTx[1] == 0xfff4);   // the 160 pair behind the 80 one
  // the rules that refuse it: the 40 MHz below it (the HT lane's fallback), one rate-set pair
  RegDomain narrow = reg;
  narrow.maxBw5 = 80;
  narrow.rule[0].maxBwMhz = 80;
  narrow.rule[1].maxBwMhz = 80;
  const PhyChoice refused = phyChoose(n, kPhyVht, 2, true, n.freq, PhyWish160{},
                                      HeWish{true, false, true, &own, &narrow});
  CHECK(refused.kind == kPhyHe && !refused.bw160 && !refused.bw80 && refused.phyMode == kWmiModeHe20);
  CHECK(refused.heMcsCount == 1 && refused.why[0]);
  // without the 160 wish the width-2 network joins at 80 MHz of the segment's centre, as the VHT lane always has
  const PhyChoice no160 = phyChoose(n, kPhyVht, 2, true, n.freq, PhyWish160{}, HeWish{true, false, false, &own, &reg});
  CHECK(no160.kind == kPhyHe && no160.bw80 && !no160.bw160 && no160.centerFreq == 5000 + 5 * 50);
  // a 2.4 GHz network that speaks HE: HE20 or HE40 of the HT operation's secondary channel
  uint8_t cap24[21] = {};   // 6 + 11 + 4 (the 2.4 GHz network names no 160)
  cap24[6] = kDot11HeWidth40In2G;
  wr16(cap24 + kDot11HeCapMacBytes + kDot11HeCapPhyBytes, 0xffaa);
  wr16(cap24 + kDot11HeCapMacBytes + kDot11HeCapPhyBytes + 2, 0xfff4);
  ScanEntry b24 = vhtNetwork(cap24, sizeof cap24, op, sizeof op);
  b24.freq = 2412;
  b24.channel = 1;
  b24.vhtOpSeen = false;
  b24.vhtOp[1] = 0;
  b24.htOp[1] = 0x05;                      // a secondary channel above (and the "same" 40 MHz bit)
  b24.htCap[0] |= kDot11HtCap40;
  WmiHeCaps own2g = ownCaps();
  own2g.cap2g = (own2g.cap2g & ~0xffu) | 0x06u;
  own2g.phy2g[0] = (own2g.phy2g[0] & ~0x1eu) | uint32_t(kDot11HeWidth40In2G);
  const PhyChoice he24 = phyChoose(b24, kPhyVht, 2, false, b24.freq, PhyWish160{},
                                   HeWish{true, false, false, &own2g, nullptr});
  CHECK(he24.kind == kPhyHe && he24.bw40 && he24.phyMode == kWmiModeHe40G && he24.heMcsCount == 1);
  CHECK((he24.peerFlags & kWmiPeerFlagHe) && !(he24.peerFlags & kWmiPeerFlag80));
}

// ================================================================================================================ the wire
// The association request's element 255, byte for byte: identifier 255, the length (21 plus PPE), the extension identifier 35,
// the masked MAC and PHY capabilities, the MCS-NSS set, and the PPE bytes only when the capability says they are advertised.
static void testAssocRequestHeIe()
{
  uint8_t ownMac[6] = {0x02, 0x50, 0x49, 0x41, 0x4e, 0x01};
  uint8_t bssid[6] = {0x10, 0x20, 0x30, 0x00, 0x00, 0x01};
  const char *ssid = "net";
  // an HE network (the element bodies of the choice test): the rates come from the mandatory set when the frame named none
  uint8_t cap[32] = {};
  cap[0] = 0x06;
  cap[6] = uint8_t(kDot11HeWidth40In2G | kDot11HeWidth4080In5G | kDot11HeWidth160In5G);
  cap[12] = kDot11HePhyCap6PpePresent;
  wr16(cap + kDot11HeCapMacBytes + kDot11HeCapPhyBytes, 0xffaa);
  wr16(cap + kDot11HeCapMacBytes + kDot11HeCapPhyBytes + 2, 0xfff4);
  uint8_t op[11] = {};
  wr32(op, (0x30u << 24) | 0x2du);
  const ScanEntry n = vhtNetwork(cap, sizeof cap, op, sizeof op);
  const WmiHeCaps own = ownCaps();
  const PhyChoice c = phyChoose(n, kPhyVht, 2, true, n.freq, PhyWish160{}, HeWish{true, false, false, &own, nullptr});
  if (!(c.kind == kPhyHe && c.he)) { std::printf("FAIL %s:%d: the choice is not HE\n", __FILE__, __LINE__); ++failures; }
  // without PPE (the capability element of the choice's own advertisement keeps the chip's PPE bit: this one clears it)
  {
    AssocRequest r;
    r.own = ownMac;
    r.bssid = bssid;
    r.ssid = reinterpret_cast<const uint8_t *>(ssid);
    r.ssidLength = 3;
    r.band5 = true;
    r.net = &n;
    r.ht = true;
    r.vht = true;
    r.wmm = true;
    PhyChoice noPpe = c;
    noPpe.heAdvPhy[6] &= uint8_t(~kDot11HePhyCap6PpePresent);
    noPpe.heAdvPpeBytes = 0;
    r.he = true;
    r.heAdvMcsBytes = noPpe.heAdvMcsBytes;
    r.heAdvMac = noPpe.heAdvMac;
    r.heAdvPhy = noPpe.heAdvPhy;
    r.heAdvMcs = noPpe.heAdvMcs;
    r.heAdvPpe = noPpe.heAdvPpe;
    r.heAdvPpeBytes = noPpe.heAdvPpeBytes;
    std::vector<uint8_t> f(512);
    const uint32_t len = dot11BuildAssocRequest(f.data(), uint32_t(f.size()), r);
    CHECK(len > 0);
    // the elements in order: SSID, rates, HT, VHT, HE (255), WMM
    uint32_t at = kDot11HeaderBytesC + 4;
    CHECK(f[at] == kDot11ElementSsid);
    at += 2 + 3;
    CHECK(f[at] == kDot11ElementRates);
    at += 2 + f[at + 1];
    if (f[at] == kDot11ElementExtRates) at += 2 + f[at + 1];
    CHECK(f[at] == kDot11ElementHtCap);
    at += 2 + kDot11HtCapBytes;
    CHECK(f[at] == kDot11ElementVhtCap);
    at += 2 + kDot11VhtCapBytes;
    const uint32_t noPpeBody = 1 + kDot11HeCapMacBytes + kDot11HeCapPhyBytes + noPpe.heAdvMcsBytes;
    CHECK(f[at] == kDot11ElementExtension && f[at + 1] == noPpeBody && f[at + 2] == kDot11ExtIdHeCap);
    CHECK(std::memcmp(f.data() + at + 3, noPpe.heAdvMac, kDot11HeCapMacBytes) == 0);
    CHECK(std::memcmp(f.data() + at + 3 + kDot11HeCapMacBytes, noPpe.heAdvPhy, kDot11HeCapPhyBytes) == 0);
    CHECK(std::memcmp(f.data() + at + 3 + kDot11HeCapMacBytes + kDot11HeCapPhyBytes, noPpe.heAdvMcs, noPpe.heAdvMcsBytes) == 0);
    at += 2 + noPpeBody;
    CHECK(f[at] == kDot11ElementVendor);   // WMM last
  }
  // with PPE (the chip's own thresholds, packed): the element's length says so
  {
    AssocRequest r;
    r.own = ownMac;
    r.bssid = bssid;
    r.ssid = reinterpret_cast<const uint8_t *>(ssid);
    r.ssidLength = 3;
    r.band5 = true;
    r.net = &n;
    r.he = true;
    r.heAdvMcsBytes = c.heAdvMcsBytes;
    r.heAdvMac = c.heAdvMac;
    r.heAdvPhy = c.heAdvPhy;
    r.heAdvMcs = c.heAdvMcs;
    r.heAdvPpe = c.heAdvPpe;
    r.heAdvPpeBytes = c.heAdvPpeBytes;
    std::vector<uint8_t> f(512);
    const uint32_t len = dot11BuildAssocRequest(f.data(), uint32_t(f.size()), r);
    CHECK(len > 0);
    bool found = false;
    for (uint32_t i = kDot11HeaderBytesC; i + 1 < len; ++i)
      if (f[i] == kDot11ElementExtension) {
        found = true;
        const uint32_t body = 1 + kDot11HeCapMacBytes + kDot11HeCapPhyBytes + c.heAdvMcsBytes;
        CHECK(f[i + 1] == body + c.heAdvPpeBytes);
        CHECK(f[i + 2] == kDot11ExtIdHeCap);
        CHECK(std::memcmp(f.data() + i + 3 + kDot11HeCapMacBytes + kDot11HeCapPhyBytes + c.heAdvMcsBytes, c.heAdvPpe, c.heAdvPpeBytes) == 0);
        break;
      }
    CHECK(found);
  }
  // the lane off: no element 255 anywhere in the frame
  {
    AssocRequest r;
    r.own = ownMac;
    r.bssid = bssid;
    r.ssid = reinterpret_cast<const uint8_t *>(ssid);
    r.ssidLength = 3;
    r.band5 = true;
    r.net = &n;
    r.ht = true;
    r.vht = true;
    r.wmm = true;
    std::vector<uint8_t> f(512);
    const uint32_t len = dot11BuildAssocRequest(f.data(), uint32_t(f.size()), r);
    CHECK(len > 0);
    bool any = false;
    for (uint32_t i = kDot11HeaderBytesC + 4; i + 1 < len;) {
      any = any || f[i] == kDot11ElementExtension;
      i += 2 + f[i + 1];
    }
    CHECK(!any);
  }
}

// The peer association's bytes: the HE words 30-39 of the fixed structure, the PPE block at 20-29, and the HE rate sets as
// the first array of structures, each entry its header (tag 0x285) and the two maps — receive first, as the wire reads them.
static void testPeerAssocHe()
{
  WmiWriter w;
  std::vector<uint8_t> buf(1024);
  PeerAssoc a;
  a.vdevId = 0;
  a.aid = 2;
  a.phyMode = kWmiModeHe80;
  a.qos = true;
  a.htRateCount = 8;
  a.he = true;
  a.heCapInfo = 0x00030062u;
  a.heCapInfoExt = 0x00000009u;
  a.heCapPhy[0] = 0x2c32263bu;
  a.heCapPhy[1] = 0x0c1e1c0eu;
  a.heCapPhy[2] = 0x000000c1u;
  a.heOps = 0x302d0000u | 0x2du;   // the top byte rides in (the builder does not mask; the choice already did)
  a.heMcsCount = 2;
  a.heMcsRx[0] = 0xffaa;
  a.heMcsTx[0] = 0xfff4;
  a.heMcsRx[1] = 0xffaa;
  a.heMcsTx[1] = 0xfff4;
  a.hePpe.numssM1 = 1;
  a.hePpe.ruMask = 0xf;
  a.hePpe.word[0] = 0x492492u;
  const uint32_t len = assocBuildPeerAssoc(w, buf.data(), uint32_t(buf.size()), a);
  CHECK(len > 0);
  uint32_t size = 0;
  const uint8_t *cmd = wmiFind(buf.data() + kWmiCmdHeaderBytes, len - kWmiCmdHeaderBytes, kWmiTagPeerAssocCmd, &size);
  CHECK(cmd && size == kWmiPeerAssocWords * 4);
  CHECK(wmiGet(cmd, kWmiPeerAssocHeCapInfoAt) == 0x00030062u);
  CHECK(wmiGet(cmd, kWmiPeerAssocHeOpsAt) == a.heOps);
  CHECK(wmiGet(cmd, kWmiPeerAssocHeCapPhyAt) == a.heCapPhy[0]);
  CHECK(wmiGet(cmd, kWmiPeerAssocHeCapPhyAt + 1) == a.heCapPhy[1]);
  CHECK(wmiGet(cmd, kWmiPeerAssocHeCapPhyAt + 2) == a.heCapPhy[2]);
  CHECK(wmiGet(cmd, kWmiPeerAssocHeMcsAt) == 2);
  CHECK(wmiGet(cmd, kWmiPeerAssocHeCapInfoExtAt) == 0x00000009u);
  CHECK(wmiGet(cmd, kWmiPeerAssocHeCapInfoInternalAt) == 0);
  CHECK(wmiGet(cmd, kWmiPeerAssocMinDataRateAt) == 0 && wmiGet(cmd, kWmiPeerAssocHeCaps6GhzAt) == 0);
  CHECK(wmiGet(cmd, 20) == 1 && wmiGet(cmd, 21) == 0xf && wmiGet(cmd, 22) == 0x492492u);   // the PPE block
  CHECK(wmiGet(cmd, 29) == 0);
  // the rate sets: the first array of structures, two entries of tag 0x285, receive map first in each
  uint32_t arraySize = 0;
  const uint8_t *array = wmiFind(buf.data() + kWmiCmdHeaderBytes, len - kWmiCmdHeaderBytes, kWmiTagArrayStruct, &arraySize);
  CHECK(array && arraySize == 2 * (kWmiTlvHeaderBytes + kWmiHeRateSetWords * 4));
  const uint32_t stride = kWmiTlvHeaderBytes + kWmiHeRateSetWords * 4;
  for (uint32_t i = 0; i < 2; ++i) {
    const uint8_t *entry = array + i * stride;
    const uint32_t header = rd32(entry);
    CHECK((header >> kWmiTlvTagShift) == kWmiTagHeRateSet && (header & 0xffffu) == kWmiHeRateSetWords * 4);
    CHECK(wmiGet(entry + kWmiTlvHeaderBytes, 0) == (i ? 0xffaau : 0xffaau));
    CHECK(wmiGet(entry + kWmiTlvHeaderBytes, 1) == 0xfff4u);
  }
  // the lane off: words 30-39 and the PPE block zero, the array empty — exactly the bytes of the image before wifi6-he
  PeerAssoc plain;
  plain.vdevId = 0;
  plain.aid = 2;
  plain.qos = true;
  plain.htRateCount = 8;
  WmiWriter w2;
  const uint32_t len2 = assocBuildPeerAssoc(w2, buf.data(), uint32_t(buf.size()), plain);
  CHECK(len2 > 0);
  const uint8_t *cmd2 = wmiFind(buf.data() + kWmiCmdHeaderBytes, len2 - kWmiCmdHeaderBytes, kWmiTagPeerAssocCmd, &size);
  CHECK(cmd2 && size == kWmiPeerAssocWords * 4);
  for (uint32_t word = 20; word <= 39; ++word) CHECK(wmiGet(cmd2, word) == 0);
  uint32_t arraySize2 = 0;
  const uint8_t *array2 = wmiFind(buf.data() + kWmiCmdHeaderBytes, len2 - kWmiCmdHeaderBytes, kWmiTagArrayStruct, &arraySize2);
  CHECK(array2 && arraySize2 == 0);
}

// The channel list and the started device: allow_he (bit 17) only with the lane.
static void testChanInfoHe()
{
  RegChannel ch;
  ch.allowed = true;
  ch.freq = 5180;
  ch.powerDbm = 20;
  CHECK(!(chanInfoWord(ch, kWmiModeLegacy5) & kWmiChanInfoAllowHe));
  CHECK((chanInfoWord(ch, kWmiModeLegacy5, true) & kWmiChanInfoAllowHe) == kWmiChanInfoAllowHe);
  RegDomain reg;
  reg.seen = true;
  reg.rules5 = 1;
  reg.rule[0].startKhz = 5150;
  reg.rule[0].endKhz = 5350;
  reg.rule[0].maxBwMhz = 160;
  reg.rule[0].powerDbm = 20;
  reg.ruleCount = 1;
  ChanList off, on;
  chanListBuild(off, reg, true);
  chanListBuild(on, reg, true, false, true);
  CHECK(off.count == on.count && on.count > 0);
  bool diff = false;
  for (uint32_t i = 0; i < on.count; ++i) {
    CHECK((off.entry[i].info & kWmiChanInfoAllowHe) == 0);
    CHECK((on.entry[i].info & kWmiChanInfoAllowHe) == kWmiChanInfoAllowHe);
    diff = diff || off.entry[i].info != on.entry[i].info;
  }
  CHECK(diff);
  ChanList back;
  chanListFallback(back, true);
  CHECK(back.count && !(back.entry[0].info & kWmiChanInfoAllowHe));
  // the started device: the channel's information word carries allow_he only when the choice said HE
  WmiWriter w;
  std::vector<uint8_t> buf(512);
  VdevStart v;
  v.vdevId = 0;
  v.freq = 5180;
  v.mode = kWmiModeHe80;
  v.allowHt = v.allowVht = v.allowHe = true;
  v.centerFreq = 5210;
  const uint32_t len = assocBuildVdevStart(w, buf.data(), uint32_t(buf.size()), v);
  CHECK(len > 0);
  uint32_t size = 0;
  const uint8_t *channel = wmiFind(buf.data() + kWmiCmdHeaderBytes, len - kWmiCmdHeaderBytes, kWmiTagChannel, &size);
  CHECK(channel && size == kWmiChannelWords * 4);
  CHECK((wmiGet(channel, 3) & kWmiChanInfoAllowHe) == kWmiChanInfoAllowHe);
  CHECK((wmiGet(channel, 3) & kWmiChanInfoModeMask) == kWmiModeHe80);
  v.allowHe = false;
  WmiWriter w2;
  const uint32_t len2 = assocBuildVdevStart(w2, buf.data(), uint32_t(buf.size()), v);
  channel = wmiFind(buf.data() + kWmiCmdHeaderBytes, len2 - kWmiCmdHeaderBytes, kWmiTagChannel, &size);
  CHECK(channel && !(wmiGet(channel, 3) & kWmiChanInfoAllowHe));
}

// ========================================================================================================== Apple80211, 570
// The fake user buffer the answers are copied into.
struct User {
  static constexpr uint64_t kBase = 0x100000000ull;
  std::vector<uint8_t> mem = std::vector<uint8_t>(4096, 0);
  bool inside(uint64_t at, uint32_t n) const { return at >= kBase && at - kBase <= mem.size() && n <= mem.size() - uint32_t(at - kBase); }
};
static int userIn(void *ctx, uint64_t from, void *to, uint32_t n)
{
  User &u = *static_cast<User *>(ctx);
  if (!u.inside(from, n)) return 14;
  std::memcpy(to, u.mem.data() + (from - User::kBase), n);
  return 0;
}
static int userOut(void *ctx, const void *from, uint64_t to, uint32_t n)
{
  User &u = *static_cast<User *>(ctx);
  if (!u.inside(to, n)) return 14;
  std::memcpy(u.mem.data() + (to - User::kBase), from, n);
  return 0;
}
static const apple::Identity kHeTestId = {"PianoWifi 1.0 (apple80211 M1)", "WCN7860", "PianoWifi"};

static void testAppleGet570()
{
  User user;
  apple::UserIo io{&user, userIn, userOut};
  std::vector<uint8_t> scratch(apple::kScratchBytes);
  auto ask = [&](apple::State &s, int32_t type) {
    apple::Req rq{};
    std::strcpy(rq.name, "en2");
    rq.type = type;
    rq.length = 36;
    rq.data = User::kBase;
    return apple::handle(s, kHeTestId, false, rq, io, scratch.data());
  };
  // no HE: the old answer (the default handler's, an unsupported request — the front end never advertised the layout)
  apple::State off;
  const apple::Answer plain = ask(off, apple::kHeCapability);
  const apple::Answer unknown = ask(off, 9999);
  CHECK(plain.error == unknown.error && plain.accepted == unknown.accepted && plain.wrote == unknown.wrote);
  CHECK(plain.error == apple::kErrUnsupported);
  // an HE association but the radio handed no words: the old answer stands
  apple::State noWords;
  noWords.association.associated = true;
  noWords.association.he = true;
  const apple::Answer noWordsAnswer = ask(noWords, apple::kHeCapability);
  CHECK(noWordsAnswer.error == unknown.error && noWordsAnswer.accepted == unknown.accepted);
  // the lane on, associated: {version 1, the MAC word, its extension, three PHY words, the two MCS supports}
  apple::State he;
  he.association.associated = true;
  he.association.he = true;
  he.heCapValid = true;
  const uint32_t words[8] = {0x00030062u, 0x00000009u, 0x2c32263bu, 0x0c1e1c0eu,
                                                             0x000000c1u, 0xfffcu, 0x00010011u, 0xfffbu};
  for (unsigned i = 0; i < 8; ++i) he.heCapWords[i] = words[i];
  const apple::Answer got = ask(he, apple::kHeCapability);
  CHECK(got.error == 0 && got.wrote == 36);
  for (unsigned i = 0; i < 8; ++i) CHECK(rd32(user.mem.data() + 4 + 4 * i) == words[i]);
  CHECK(rd32(user.mem.data()) == 1);
  // not associated any more: the old answer again
  he.association.associated = false;
  const apple::Answer idle = ask(he, apple::kHeCapability);
  CHECK(idle.error == unknown.error && idle.accepted == unknown.accepted);
}

// ==================================================================================================== the P1 regression tests
// P1-2: the real firmware nests its 0x210 MAC/PHY capabilities inside an array-of-structures TLV; the top-level form of the
// model above was the only one believed before. The walk takes the entry that actually speaks HE, with strict bounds.
static void testNestedMacPhyCapsParse()
{
  const uint32_t entryBytes = 4 + kWmiMacPhyCapsWords * 4;
  auto nestedEvent = [](uint32_t containerBytes) {
    std::vector<uint8_t> payload;
    std::vector<uint8_t> ev(4 + 19 * 4, 0);
    putTlv(ev.data(), kExtEventTag, 19 * 4);
    wr32(ev.data() + 4 + 4 * kWmiSvcRdyExtHeCapAt, 0x00030062);
    wr32(ev.data() + 4 + 4 * kWmiSvcRdyExtHeCapExtAt, 0x00000009);
    payload.insert(payload.end(), ev.begin(), ev.end());
    std::vector<uint8_t> container(4 + 2 * entryBytes, 0);
    putTlv(container.data(), kWmiTagArrayStruct, containerBytes ? containerBytes : 2 * entryBytes);
    uint8_t *first = container.data() + 4;                          // the other MAC's entry: all silent
    uint8_t *second = container.data() + 4 + entryBytes;            // the one that speaks HE
    putTlv(first, kMacPhyTag, kWmiMacPhyCapsWords * 4);
    putTlv(second, kMacPhyTag, kWmiMacPhyCapsWords * 4);
    auto put = [&](const uint8_t *at, uint32_t word, uint32_t v) { wr32(const_cast<uint8_t *>(at) + 4 + 4 * word, v); };
    put(second, kWmiMacPhyHeCap2gAt, 0x00010011u);
    put(second, kWmiMacPhyHeMcs2gAt, 0xfffa);
    put(second, kWmiMacPhyHeCap5gAt, 0x00030062u);
    put(second, kWmiMacPhyHeMcs5gAt, 0xfffc);
    put(second, kWmiMacPhyHeCapPhy5gAt, 0x2c32263bu);
    put(second, kWmiMacPhyHeCapPhy5gAt + 1, 0x0c1e1c0eu);
    put(second, kWmiMacPhyHeCapPhy5gAt + 2, 0x000000c1u);
    put(second, kWmiMacPhyHeCap5gExtAt, 0x00000009u);
    put(second, kWmiMacPhyHeCapInternalAt, 0x000000aau);
    payload.insert(payload.end(), container.begin(), container.end());
    return payload;
  };
  {
    const std::vector<uint8_t> payload = nestedEvent(0);
    WmiHeCaps he;
    CHECK(wmiParseHeCaps(he, payload.data(), uint32_t(payload.size())));
    CHECK(he.seen);
    CHECK(he.cap2g == 0x00010011u && he.suppMcs2g == 0xfffa);
    CHECK(he.cap5g == 0x00030062u && he.suppMcs5g == 0xfffc);   // the speaker's words, not the silent first entry's
    CHECK(he.cap5gExt == 0x00000009u && he.capInternal == 0x000000aau);
    CHECK(he.phy5g[0] == 0x2c32263bu && he.phy5g[2] == 0x000000c1u);
    CHECK(he.eventCap == 0x00030062u && he.eventCapExt == 0x00000009u);
  }
  {   // a nested entry cut one word short is no HE at all (nothing of it believed)
    std::vector<uint8_t> cut = nestedEvent(2 * entryBytes);
    cut.resize(cut.size() - 4);   // the container's last word gone: the speaker's entry no longer reaches its 59 words
    WmiHeCaps he;
    CHECK(!wmiParseHeCaps(he, cut.data(), uint32_t(cut.size())) && !he.seen);
    CHECK(he.eventCap == 0x00030062u && he.eventCapExt == 0x00000009u);   // the event's own words were still read
  }
  {   // a container whose header claims more than the message carries ends the walk: no HE
    std::vector<uint8_t> lying = nestedEvent(3 * entryBytes);   // the container claims three entries, carries two
    WmiHeCaps he;
    CHECK(!wmiParseHeCaps(he, lying.data(), uint32_t(lying.size())) && !he.seen);
  }
}

// P1-5: the PPE thresholds' length from a **seven**-bit header (three of streams-minus-one, four of RU bitmask): two
// streams and one RU are 19 bits, three bytes — the old four-bit header counted two.
static void testPpeFormula()
{
  CHECK(hePpeFieldBytes(uint8_t(1) | uint8_t(1u << kDot11HePpeRuShift)) == 3);   // 2 NSS x 1 RU: ceil(19/8)
  CHECK(hePpeFieldBytes(uint8_t(0) | uint8_t(1u << kDot11HePpeRuShift)) == 2);   // 1 NSS x 1 RU: ceil(13/8)
  CHECK(hePpeFieldBytes(uint8_t(1) | uint8_t(0xfu << kDot11HePpeRuShift)) == 7); // 2 NSS x 4 RUs: ceil(55/8)
  CHECK(hePpeFieldBytes(0) == 1);   // the header alone rounds to its byte
  const uint32_t widest = hePpeFieldBytes(uint8_t(7) | uint8_t(0xfu << kDot11HePpeRuShift));   // 8 NSS x 4 RUs
  CHECK(widest <= kDot11HePpeMaxBytes);
  // the packer writes the same length and the unpacker reads it back (two streams, one RU)
  WmiHePpe in;
  in.numssM1 = 1;
  in.ruMask = 1;
  in.word[0] = 0x15;
  in.word[1] = 0x2a;
  uint8_t packed[kDot11HePpeMaxBytes] = {};
  const uint32_t packedBytes = hePpePack(in, packed);
  CHECK(packedBytes == 3);
  const WmiHePpe back = hePpeUnpack(packed, packedBytes);
  CHECK(back.numssM1 == 1 && back.ruMask == 1 && back.word[0] == 0x15 && back.word[1] == 0x2a);
}

// P1-6: a HE capability body is believed only whole for its own content — the width bits make the MCS-NSS set 8 or 12
// bytes, and a PPE-present body carries the thresholds (the old fixed 21-byte gate took the cut ones).
static void testHeCapCompleteness()
{
  uint8_t base[21] = {};   // 80 MHz only, no PPE: the old minimum, still whole
  CHECK(heCapBodyComplete(base, sizeof base));
  CHECK(!heCapBodyComplete(base, 20));
  CHECK(!heCapBodyComplete(nullptr, 21));
  uint8_t w160[25] = {};   // 160 named: the set is 8 bytes, the body 25
  w160[6] = kDot11HeWidth160In5G;
  CHECK(heCapBodyComplete(w160, sizeof w160));
  CHECK(!heCapBodyComplete(w160, 24));   // the 160 pair cut off
  uint8_t w8080[29] = {};   // 80+80 named: the set is 12 bytes, the body 29
  w8080[6] = uint8_t(kDot11HeWidth160In5G | kDot11HeWidth80p80In5G);
  CHECK(heCapBodyComplete(w8080, sizeof w8080));
  CHECK(!heCapBodyComplete(w8080, 28));
  uint8_t ppe[28] = {};   // 160 named and PPE present: 25 + the thresholds of two streams and one RU (3)
  ppe[6] = kDot11HeWidth160In5G;
  ppe[12] = kDot11HePhyCap6PpePresent;
  ppe[25] = uint8_t(1) | uint8_t(1u << kDot11HePpeRuShift);
  CHECK(heCapBodyComplete(ppe, sizeof ppe));
  CHECK(!heCapBodyComplete(ppe, 27));   // the thresholds cut inside their bits
  CHECK(!heCapBodyComplete(ppe, 26));   // not even the PPE header byte
  // and through the beacon parse: the cut ones are not believed, the whole one is
  uint8_t op[6] = {};
  wr32(op, 0x2du);
  wr16(op + 4, 0xfffb);
  {
    const std::vector<uint8_t> cut = beaconWithHe(w160, 24, op, sizeof op);
    ScanEntry e;
    bool isProbe = true;
    CHECK(wmiParseBeacon(e, cut.data(), uint32_t(cut.size()), isProbe));
    CHECK(!e.heCapSeen && e.heOpSeen);
    const std::vector<uint8_t> whole = beaconWithHe(w160, sizeof w160, op, sizeof op);
    ScanEntry ok;
    CHECK(wmiParseBeacon(ok, whole.data(), uint32_t(whole.size()), isProbe));
    CHECK(ok.heCapSeen && ok.heCapLength == sizeof w160);
    const std::vector<uint8_t> cutPpe = beaconWithHe(ppe, 26, op, sizeof op);
    ScanEntry p;
    CHECK(wmiParseBeacon(p, cutPpe.data(), uint32_t(cutPpe.size()), isProbe));
    CHECK(!p.heCapSeen);
  }
}

// P1-7: the HE operation's optional VHT-operation information is **three** bytes behind the six fixed ones — the 9-byte
// VHT-present form carries the width the choice reads; a body cut before it reads nothing past its end.
static void testHeOpVhtInfoWidths()
{
  const WmiHeCaps own = ownCaps();
  uint8_t cap[21] = {};   // 80 MHz only, no PPE
  cap[6] = uint8_t(kDot11HeWidth40In2G | kDot11HeWidth4080In5G);
  wr16(cap + kDot11HeCapMacBytes + kDot11HeCapPhyBytes, 0xffaa);
  wr16(cap + kDot11HeCapMacBytes + kDot11HeCapPhyBytes + 2, 0xfff4);
  const ScanEntry net = vhtNetwork(cap, sizeof cap, nullptr, 0);
  ScanEntry nine = net;
  uint8_t op9[9] = {};   // the fixed six, then the VHT information: width 1 at the segment 42 centre
  wr32(op9, (1u << 14) | 0x2du);
  wr16(op9 + 4, 0xfffb);
  op9[6] = 1;
  op9[7] = 42;
  op9[8] = 0;
  nine.heOpSeen = true;
  nine.heOpLength = sizeof op9;
  for (unsigned i = 0; i < sizeof op9; ++i) nine.heOp[i] = op9[i];
  nine.vhtOpSeen = false;   // the width's only source is the HE operation now
  nine.vhtOp[1] = 0;
  const PhyChoice c = phyChoose(nine, kPhyVht, 2, true, nine.freq, PhyWish160{}, HeWish{true, false, false, &own, nullptr});
  CHECK(c.kind == kPhyHe && c.bw80 && c.centerFreq == 5000 + 5 * 42 && c.phyMode == kWmiModeHe80);
  // the same present bit with the information cut off (8 bytes): nothing is read past the body, the join is 20 MHz
  ScanEntry cut = nine;
  cut.heOpLength = 8;
  const PhyChoice shortBody = phyChoose(cut, kPhyVht, 2, true, cut.freq, PhyWish160{}, HeWish{true, false, false, &own, nullptr});
  CHECK(shortBody.kind == kPhyHe && !shortBody.bw80 && !shortBody.bw160);
  CHECK(shortBody.centerFreq == 0 && shortBody.why[0]);
}

// P1-4: the width selection reads the intersection of the chip's and the network's width bits, and a downgrade rebuilds
// the flags and the centre from the standing width — nothing of the VHT lane's attempt survives into the HE join.
static void testHeWidthIntersection()
{
  const WmiHeCaps own = ownCaps();
  RegDomain reg;
  reg.seen = true;
  reg.maxBw5 = 160;
  reg.rules5 = 2;
  reg.rule[0].startKhz = 5150; reg.rule[0].endKhz = 5250; reg.rule[0].maxBwMhz = 160; reg.rule[0].powerDbm = 20;
  reg.rule[1].startKhz = 5250; reg.rule[1].endKhz = 5350; reg.rule[1].maxBwMhz = 160; reg.rule[1].powerDbm = 20;
  reg.ruleCount = 2;
  RegDomain narrow = reg;
  narrow.maxBw5 = 80;
  narrow.rule[0].maxBwMhz = 80;
  narrow.rule[1].maxBwMhz = 80;
  uint8_t op6[6] = {};   // the operation: its parameters only (no VHT information of its own)
  wr32(op6, 0x2du);
  wr16(op6 + 4, 0xfffb);
  uint8_t capNo160[21] = {};   // the network claims 160 in its VHT operation but its HE capability names no 160
  capNo160[6] = uint8_t(kDot11HeWidth40In2G | kDot11HeWidth4080In5G);
  wr16(capNo160 + kDot11HeCapMacBytes + kDot11HeCapPhyBytes, 0xffaa);
  wr16(capNo160 + kDot11HeCapMacBytes + kDot11HeCapPhyBytes + 2, 0xfff4);
  ScanEntry n = vhtNetwork(capNo160, sizeof capNo160, op6, sizeof op6);
  n.vhtOp[0] = 2;
  n.vhtOp[1] = 50;
  const PhyChoice noAp160 = phyChoose(n, kPhyVht, 2, true, n.freq, PhyWish160{}, HeWish{true, false, true, &own, &reg});
  CHECK(noAp160.kind == kPhyHe && !noAp160.bw160 && !noAp160.bw80);
  CHECK(!(noAp160.peerFlags & kWmiPeerFlag160) && !(noAp160.peerFlags & kWmiPeerFlag80));
  CHECK(noAp160.centerFreq == 0 && noAp160.phyMode == kWmiModeHe20);
  // the chip without its own 160 bit: the same refusal (the intersection's other half)
  WmiHeCaps own80 = ownCaps();
  own80.phy5g[0] &= ~uint32_t(kDot11HeWidth160In5G);
  uint8_t cap160[25] = {};
  cap160[6] = uint8_t(kDot11HeWidth40In2G | kDot11HeWidth4080In5G | kDot11HeWidth160In5G);
  wr16(cap160 + kDot11HeCapMacBytes + kDot11HeCapPhyBytes, 0xffaa);
  wr16(cap160 + kDot11HeCapMacBytes + kDot11HeCapPhyBytes + 2, 0xfff4);
  wr16(cap160 + kDot11HeCapMacBytes + kDot11HeCapPhyBytes + 4, 0xffaa);
  wr16(cap160 + kDot11HeCapMacBytes + kDot11HeCapPhyBytes + 6, 0xfff4);
  ScanEntry wide = vhtNetwork(cap160, sizeof cap160, op6, sizeof op6);
  wide.vhtOp[0] = 2;
  wide.vhtOp[1] = 50;
  const PhyChoice noOwn160 = phyChoose(wide, kPhyVht, 2, true, wide.freq, PhyWish160{}, HeWish{true, false, true, &own80, &reg});
  CHECK(noOwn160.kind == kPhyHe && !noOwn160.bw160 && noOwn160.centerFreq == 0 && !(noOwn160.peerFlags & kWmiPeerFlag160));
  // the downgrade rebuild: the VHT lane tried the width-2 network as 80 MHz at the 160 centre (the wish's 160 was on and
  // the rules refuse) — the HE join keeps neither that flag nor that centre
  const PhyChoice refused = phyChoose(wide, kPhyVht, 2, true, wide.freq, PhyWish160{}, HeWish{true, false, true, &own, &narrow});
  CHECK(refused.kind == kPhyHe && !refused.bw160 && !refused.bw80);
  CHECK(!(refused.peerFlags & kWmiPeerFlag80) && !(refused.peerFlags & kWmiPeerFlag160));
  CHECK(refused.centerFreq == 0 && refused.phyMode == kWmiModeHe20 && refused.why[0]);
  // 2.4 GHz: the HT lane's 40 MHz stands only when both HE width sets name 40 there too; without one, the HE join is 20
  // MHz with its flag dropped and its centre rebuilt
  uint8_t cap24[21] = {};
  cap24[6] = kDot11HeWidth40In2G;
  wr16(cap24 + kDot11HeCapMacBytes + kDot11HeCapPhyBytes, 0xffaa);
  wr16(cap24 + kDot11HeCapMacBytes + kDot11HeCapPhyBytes + 2, 0xfff4);
  ScanEntry b24 = vhtNetwork(cap24, sizeof cap24, op6, sizeof op6);
  b24.freq = 2412;
  b24.channel = 1;
  b24.vhtOpSeen = false;
  b24.vhtOp[1] = 0;
  b24.htOp[1] = 0x05;
  b24.htCap[0] |= kDot11HtCap40;
  WmiHeCaps own2g = ownCaps();
  own2g.cap2g = (own2g.cap2g & ~0xffu) | 0x06u;
  own2g.phy2g[0] = (own2g.phy2g[0] & ~0x1eu) | uint32_t(kDot11HeWidth40In2G);
  const PhyChoice he24 = phyChoose(b24, kPhyVht, 2, false, b24.freq, PhyWish160{}, HeWish{true, false, false, &own2g, nullptr});
  CHECK(he24.kind == kPhyHe && he24.bw40 && he24.phyMode == kWmiModeHe40G && he24.centerFreq == 2422);
  uint8_t cap24_20[21] = {};
  wr16(cap24_20 + kDot11HeCapMacBytes + kDot11HeCapPhyBytes, 0xffaa);
  wr16(cap24_20 + kDot11HeCapMacBytes + kDot11HeCapPhyBytes + 2, 0xfff4);
  ScanEntry b20 = b24;
  b20.heCapLength = sizeof cap24_20;
  for (unsigned i = 0; i < sizeof cap24_20; ++i) b20.heCap[i] = cap24_20[i];
  const PhyChoice he20 = phyChoose(b20, kPhyVht, 2, false, b20.freq, PhyWish160{}, HeWish{true, false, false, &own2g, nullptr});
  CHECK(he20.kind == kPhyHe && !he20.bw40 && he20.phyMode == kWmiModeHe20G && he20.centerFreq == 0);
  CHECK(!(he20.peerFlags & kWmiPeerFlag40));
}

// ledger 18 (2026-12-07): the chip's own service-ready-ext word (the parse fixture's `0x2c32263b`: byte 0 `0x3b`, width bits
// `0x1a`) names 40 MHz in 2 GHz, 160 and 80+80 in 5 GHz but **not** 40/80 MHz in 5 GHz. A HE network whose access point
// names the VHT operation's width 1 with its segment therefore joins HE 80 MHz (mode 18) at that segment's centre with the
// 80 MHz peer flag: the reference composes the 80 MHz chandef from the network's VHT operation and never gates it on HE PHY
// capability 0; the intersection keeps deciding only 160 MHz and 80+80.
static void testHeWidthKeepsVht80()
{
  WmiHeCaps real = ownCaps();
  real.phy5g[0] = 0x2c32263bu;   // the firmware's word as the fixture sends it: the 0x04 bit absent
  CHECK((real.phy5g[0] & kDot11HeWidthMask) ==
        uint32_t(kDot11HeWidth40In2G | kDot11HeWidth160In5G | kDot11HeWidth80p80In5G));
  uint8_t cap[25] = {};   // the network names 160 (the set is 8 bytes), no PPE
  cap[0] = 0x06;
  cap[6] = uint8_t(kDot11HeWidth40In2G | kDot11HeWidth4080In5G | kDot11HeWidth160In5G);
  wr16(cap + kDot11HeCapMacBytes + kDot11HeCapPhyBytes, 0xffaa);
  wr16(cap + kDot11HeCapMacBytes + kDot11HeCapPhyBytes + 2, 0xfff4);
  wr16(cap + kDot11HeCapMacBytes + kDot11HeCapPhyBytes + 4, 0xffaa);
  wr16(cap + kDot11HeCapMacBytes + kDot11HeCapPhyBytes + 6, 0xfff4);
  uint8_t op[6] = {};
  wr32(op, 0x2du);
  wr16(op + 4, 0xfffb);
  const ScanEntry n = vhtNetwork(cap, sizeof cap, op, sizeof op);   // VHT operation: width 1, segment 42 (5210 MHz)
  {   // the 160 wish off: the intersection's 80 MHz bit is absent, yet the HE join keeps the VHT lane's 80 MHz
    const PhyChoice off = phyChoose(n, kPhyVht, 2, true, n.freq, PhyWish160{}, HeWish{true, false, false, &real, nullptr});
    CHECK(off.kind == kPhyHe && off.he && off.bw80 && !off.bw160);
    CHECK(off.phyMode == kWmiModeHe80 && kWmiModeHe80 == 18u);   // the HE 80 MHz mode the firmware takes
    CHECK(off.centerFreq == 5000 + 5 * 42);                      // the VHT operation's segment, kept
    CHECK((off.peerFlags & kWmiPeerFlagHe) && (off.peerFlags & kWmiPeerFlag80) && (off.peerFlags & kWmiPeerFlagVht));
    CHECK(!off.why[0]);   // not a downgrade note: the width is the network's own
    CHECK(off.heMcsCount == 1 && off.heMcsRx[0] == 0xfffa);      // the 80 MHz pair of rate sets
  }
  {   // the 160 wish on: a width 1 network never reaches the 160 branch; the join still keeps the 80 MHz
    RegDomain reg;
    reg.seen = true;
    reg.maxBw5 = 160;
    reg.rules5 = 2;
    reg.rule[0].startKhz = 5150; reg.rule[0].endKhz = 5250; reg.rule[0].maxBwMhz = 160; reg.rule[0].powerDbm = 20;
    reg.rule[1].startKhz = 5250; reg.rule[1].endKhz = 5350; reg.rule[1].maxBwMhz = 160; reg.rule[1].powerDbm = 20;
    reg.ruleCount = 2;
    const PhyChoice on = phyChoose(n, kPhyVht, 2, true, n.freq, PhyWish160{}, HeWish{true, false, true, &real, &reg});
    CHECK(on.kind == kPhyHe && on.bw80 && on.phyMode == kWmiModeHe80 && on.centerFreq == 5000 + 5 * 42);
    CHECK((on.peerFlags & kWmiPeerFlag80) && !(on.peerFlags & kWmiPeerFlag160));
    // the intersection keeps deciding 160 MHz: this word names it (bit 0x08), so a width 2 network the
    // intersection allows joins HE160, and one whose HE capability names no 160 is refused — the P1-review
    // downgrade unchanged (nothing of the VHT lane's 160 attempt survives).
    ScanEntry wide = n;
    wide.vhtOp[0] = 2;
    wide.vhtOp[1] = 50;
    const PhyChoice he160 = phyChoose(wide, kPhyVht, 2, true, wide.freq, PhyWish160{}, HeWish{true, false, true, &real, &reg});
    CHECK(he160.kind == kPhyHe && he160.bw160 && he160.phyMode == kWmiModeHe160 && he160.centerFreq == 5000 + 5 * 50);
    uint8_t capNo160[21] = {};   // the network names no 160: the intersection refuses it
    capNo160[6] = uint8_t(kDot11HeWidth40In2G | kDot11HeWidth4080In5G);
    wr16(capNo160 + kDot11HeCapMacBytes + kDot11HeCapPhyBytes, 0xffaa);
    wr16(capNo160 + kDot11HeCapMacBytes + kDot11HeCapPhyBytes + 2, 0xfff4);
    ScanEntry noName = vhtNetwork(capNo160, sizeof capNo160, op, sizeof op);
    noName.vhtOp[0] = 2;
    noName.vhtOp[1] = 50;
    const PhyChoice refused = phyChoose(noName, kPhyVht, 2, true, noName.freq, PhyWish160{}, HeWish{true, false, true, &real, &reg});
    CHECK(refused.kind == kPhyHe && !refused.bw160 && !refused.bw80);
    CHECK(!(refused.peerFlags & kWmiPeerFlag160) && !(refused.peerFlags & kWmiPeerFlag80));
    CHECK(refused.phyMode == kWmiModeHe20 && refused.centerFreq == 0);   // the intersection's refusal says nothing (P1-4)
  }
}

// P1-8: the peer association's `peer_he_cap_info_ext` is the MAC capability's own extension — the 16 bits at +4 of the
// 6-byte MAC capability, never the first two PHY bytes behind it.
static void testHeMacCapExt16()
{
  const WmiHeCaps own = ownCaps();
  uint8_t cap[29] = {};   // the 0xff width byte names 160 and 80+80: the set is 12, the body 29
  cap[0] = 0x06;
  cap[4] = 0x34;
  cap[5] = 0x12;   // the MAC capability's extension word: 0x1234
  cap[6] = 0xff;
  cap[7] = 0xff;   // the first two PHY bytes, as hostile as they come
  wr16(cap + kDot11HeCapMacBytes + kDot11HeCapPhyBytes, 0xffaa);
  wr16(cap + kDot11HeCapMacBytes + kDot11HeCapPhyBytes + 2, 0xfff4);
  uint8_t opX[6] = {};
  wr32(opX, 0x2du);
  const ScanEntry n = vhtNetwork(cap, sizeof cap, opX, sizeof opX);
  const PhyChoice c = phyChoose(n, kPhyVht, 2, true, n.freq, PhyWish160{}, HeWish{true, false, false, &own, nullptr});
  CHECK(c.kind == kPhyHe);
  CHECK(c.heCapInfoExt == 0x1234u);   // the MAC extension only; the PHY bytes' 0xffff are not in it
  CHECK(c.heCapInfoExt >> 16 == 0);
}

int main()
{
  testConstants();
  testHeCapsParse();
  testNestedMacPhyCapsParse();
  testBeaconHeParse();
  testHeCapCompleteness();
  testPpeFormula();
  testPhyChooseOff();
  testPhyChooseHe();
  testPhyChooseHe160();
  testHeOpVhtInfoWidths();
  testHeWidthIntersection();
  testHeWidthKeepsVht80();
  testHeMacCapExt16();
  testAssocRequestHeIe();
  testPeerAssocHe();
  testChanInfoHe();
  testAppleGet570();
  std::printf(failures ? "he_host: %d check(s) failed\n" : "he_host: all passed\n", failures);
  return failures ? 1 : 0;
}
