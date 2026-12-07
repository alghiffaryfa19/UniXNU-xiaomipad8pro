// SPDX-License-Identifier: BSD-2-Clause-Patent
// PianoWifi level 7: HT and VHT (piano-wifi-phy, boot 10r). Boot 10q measured about 24 Mbit/s of TCP over the legacy
// association every level up to 10q made: the 54 Mbit/s rate's ceiling. This header decides, from the access point's elements as
// its frames carried them (WifiWmi.h ScanEntry) and from what this station can do (two chains, LDPC, short guard intervals, 20,
// 40 and 80 MHz), what the association offers and what the firmware is told about the peer: the mode, the bandwidth and its
// centre frequency, the peer's flags, its HT capabilities and rates, its VHT capabilities and rate maps, the rate-control
// capabilities. The rules are 802.11's (the capability and operation elements) and the firmware's own (the facts of its peer
// association command, read from the Ubuntu tree's behaviour: docs/drivers/wifi.md section 3); no code of that tree is here.
//
// The receive block-ack agreements these associations need are WifiBa.h's (boot 10s; 10r without them: 4.3 Mbit/s). 160 MHz
// joined here in wifi-gap (20261130-gap-wifi-bands). HE (802.11ax) joined here in wifi6-he (20261202), strictly opt-in
// (piano-wifi-he=1): with the switch absent or 0 the choice below is exactly the one before it.
#pragma once
#include <stdint.h>
#include "WifiHw.h"
#include "WifiWmi.h"
#include "WifiAssoc.h"   // the regulatory event the 160 MHz wish is checked against (WifiAssoc.h has none of this header)

namespace pianowifi {

// What this station offers (the association request's elements): HT with LDPC, both short guard intervals, 20/40 MHz, SM power
// save off, one receive STBC stream, MCS 0-15 (two streams), A-MPDUs up to 64 KiB; VHT with receive LDPC, the 80 MHz short guard
// interval, one receive STBC stream, MCS 0-9 on two streams, A-MPDUs up to 64 KiB, and the supported-channel-width set 2 —
// 160 MHz and 80+80 MHz — advertised unconditionally from the chip's own capability (20261201-wifi-160: the root cause was the
// element's width set 0, "20 and 40 MHz only", which made the access point serve 20 MHz although the join asked 80 MHz;
// the reference ath12k_create_vht_cap carries the firmware's width set verbatim, mac.c:8566-8574 + util.c:2571-2588 — this
// station says what the chip can do, whatever the join chose).
constexpr uint16_t kOwnHtCap = kDot11HtCapLdpc | kDot11HtCap40 | kDot11HtCapSmPsDisabled | kDot11HtCapSgi20 | kDot11HtCapSgi40 |
                               (1u << kDot11HtCapRxStbcShift);
constexpr uint8_t kOwnAmpduParams = 0x03;   // the largest A-MPDU 2^(13+3)-1 bytes, no minimum spacing
constexpr uint32_t kOwnVhtCap = kDot11VhtCapRxLdpc | kDot11VhtCapSgi80 | kDot11VhtCapRxStbc1 | (3u << kDot11VhtCapAmpduShift) |
                               (2u << kDot11VhtCapWidthShift);
constexpr uint16_t kOwnVhtMcsMap = 0xfffa;  // streams 1 and 2: MCS 0-9; 3-8: none

enum PhyKind : uint32_t { kPhyLegacy = 0, kPhyHt = 1, kPhyVht = 2, kPhyHe = 3 };   // wifi6-he: 3 is HE

struct PhyChoice {
  uint32_t kind = kPhyLegacy;       // what is used (the wish limited by the network and the band)
  bool qos = false, bw40 = false, bw80 = false, bw160 = false, ht40Above = false;
  bool spanRadar = false;           // the 160 MHz's span holds radar subchannels (WifiAssoc.h vht160Allowed): start passive
  uint32_t phyMode = kWmiModeLegacy5;
  uint32_t centerFreq = 0;          // the operating width's centre (0: the channel's own)
  uint32_t peerFlags = 0, htCaps = 0, maxMpdu = 0, mpduDensity = 0, rateCaps = 0, nss = 1, vhtCaps = 0;
  uint8_t htRates[16] = {};
  uint32_t htRateCount = 0;
  // the VHT rate set as the firmware reads it (its "receive" is the peer's transmit: the field names are the wire's)
  uint32_t vhtRxMaxRate = 0, vhtRxMcs = 0, vhtTxMaxRate = 0, vhtTxMcs = 0;
  const char *why = "";             // why the wish was cut down (the log says it)
  // wifi6-he: the HE association's pieces. `he` set: the peer association carries the words below (WifiAssoc.h PeerAssoc), the
  // association request carries the advertised capability (element 255, extension 35, the width set masked as the reference
  // masks it for a station), and the network's HE operation's low 24 bits go out as the peer's heOps.
  bool he = false;
  uint32_t heCapInfo = 0, heCapInfoExt = 0, heCapInfoInternal = 0;
  uint32_t heCapPhy[3] = {};
  uint32_t heOps = 0;
  uint32_t heMcsCount = 0;                                  // the HE rate-set entries (1: 80 MHz, 2: 160 behind it)
  uint32_t heMcsRx[kWmiHeRateSetsMax] = {}, heMcsTx[kWmiHeRateSetsMax] = {};
  WmiHePpe hePeerPpe;                                       // the network's PPE thresholds, from its capability element
  // our own capability, read for the association request: MAC 6 bytes, PHY 11, the MCS-NSS set 4, PPE when present
  uint8_t heAdvMac[kDot11HeCapMacBytes] = {}, heAdvPhy[kDot11HeCapPhyBytes] = {}, heAdvMcs[kDot11HeAdvMcsMaxBytes] = {};
  uint32_t heAdvMcsBytes = 0;                     // 4, or 8 when the masked width set keeps 160 (the set is variable)
  uint8_t heAdvPpe[kDot11HePpeMaxBytes] = {};
  uint32_t heAdvPpeBytes = 0;
};

// The HE wish (wifi6-he, opt-in): `enabled` from piano-wifi-he / machdep.piano_wifi_he (default 0 — with it off nothing in
// phyChoose reads a word of this), `own` the chip's HE words from every boot's service-ready-ext event (WifiWmi.h WmiHeCaps;
// null or unseen: no HE), `he160` the 160 MHz wish (the same piano-wifi-160mhz bit the VHT160 join takes; its regulatory lane
// vht160Allowed is the HE160 one too). 6 GHz is out of this lane: the CN rule blocks it and nothing here reads it.
struct HeWish {
  bool enabled = false, validated = false, he160 = false;
  const WmiHeCaps *own = nullptr;
  const RegDomain *reg = nullptr;
};

// The 160 MHz wish (wifi-gap, 20261130-gap-wifi-bands; owner 11-30 18:0x "160 MHz 频宽可以打开"): piano-wifi-160mhz /
// machdep.piano_wifi_160mhz, default on. With it off the choice is exactly the one before it (any VHT width joins as 80 MHz at
// its segment's centre); with it on, width 2 joins as VHT160 (mode 15) at its segment's centre when the domain's rules allow
// it, and a width 2 the rules refuse and a width 3 (80+80) take the 40 MHz below it instead of today's wrong 80 MHz claim.
struct PhyWish160 {
  bool enabled = false;
  const RegDomain *reg = nullptr;
  bool validated = false;           // read the rules the way the validated snapshot does (band and flag checks)
};

namespace phydetail {
inline uint16_t get16(const uint8_t *p) { return uint16_t(p[0] | p[1] << 8); }
inline uint32_t get32(const uint8_t *p) { return uint32_t(p[0]) | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24; }
// The HT minimum MPDU spacing code (0-7) in microseconds, as the firmware takes it.
inline uint32_t densityUs(uint32_t code)
{
  static const uint8_t kUs[8] = {0, 1, 1, 1, 2, 4, 8, 16};
  return kUs[code & 7];
}
// A VHT MCS map limited to this station's (the lower of the two per stream; 3 is "none").
inline uint16_t vhtLimit(uint16_t theirs, uint16_t ours)
{
  uint16_t out = 0;
  for (unsigned s = 0; s < 8; ++s) {
    const unsigned a = (theirs >> (2 * s)) & 3, b = (ours >> (2 * s)) & 3;
    const unsigned v = (a == 3 || b == 3) ? 3 : (a < b ? a : b);
    out = uint16_t(out | v << (2 * s));
  }
  return out;
}
// The MCS-NSS set's length from the width bits of PHY capability 0 and the PPE thresholds' length from their header byte
// (the standard's rules): heMcsNssSetBytes and hePpeFieldBytes of WifiWmi.h, shared with the beacon parse's completeness
// check — one copy of each formula, so the read side and the write side can never drift.
// wifi6-he: the HE MCS-NSS maps are the same two-bits-per-stream discipline (0 0-7, 1 0-9, 2 0-11, 3 none), so the intersection
// is the same function's.
constexpr uint16_t heOwnMap(unsigned chains)
{
  // this station's own advertised map: MCS 0-11 on every chain it has, "none" beyond (the reference builds exactly this from
  // its chain count)
  uint16_t out = 0;
  for (unsigned s = 0; s < 8; ++s) out = uint16_t(out | (s < chains ? kDot11HeMcsSupport0_11 : kDot11HeMcsNotSupported) << (2 * s));
  return out;
}
inline uint8_t hePpeBytes(const uint8_t *ppe)   // the IE's PPE length from its header byte (the standard's rule)
{
  unsigned ru = 0;
  for (unsigned i = 0; i < 4; ++i) ru += ((ppe[0] & kDot11HePpeRuMask) >> kDot11HePpeRuShift) >> i & 1u;
  const unsigned nss = (ppe[0] & kDot11HePpeNssMask) + 1;
  return uint8_t((4 + ru * nss * 6 + 7) >> 3);
}
// The chip's PPE words into the IE's bit-packed bytes, as the reference's own conversion writes it: the header byte, then each
// set RU's 6 bits per stream, every group's halves swapped (the standard's bit order).
inline uint32_t hePpePack(const WmiHePpe &in, uint8_t *out)
{
  for (uint32_t i = 0; i < kDot11HePpeMaxBytes; ++i) out[i] = 0;
  out[0] = uint8_t(in.numssM1 & kDot11HePpeNssMask) | uint8_t((in.ruMask << kDot11HePpeRuShift) & kDot11HePpeRuMask);
  uint32_t bit = 7;
  for (uint32_t nss = 0; nss <= (in.numssM1 & kDot11HePpeNssMask); ++nss) {
    for (uint32_t ru = 0; ru < 4; ++ru) {
      if (!(in.ruMask & (1u << ru))) continue;
      const uint32_t val = ((in.word[nss] >> (ru * 6)) & 0x3f);
      const uint32_t swapped = ((val >> 3) & 0x7) | ((val & 0x7) << 3);
      for (int i = 5; i >= 0; --i) {
        if (bit / 8 >= kDot11HePpeMaxBytes) return kDot11HePpeMaxBytes;
        out[bit / 8] |= uint8_t(((swapped >> i) & 0x1) << (bit % 8));
        ++bit;
      }
    }
  }
  return uint8_t(hePpeFieldBytes(out[0]));
}
// The IE's PPE bytes back into the words the peer association carries (the reference's inverse of the above).
inline WmiHePpe hePpeUnpack(const uint8_t *in, uint32_t bytes)
{
  WmiHePpe out;
  if (!bytes) return out;
  out.numssM1 = in[0] & kDot11HePpeNssMask;
  out.ruMask = (in[0] & kDot11HePpeRuMask) >> kDot11HePpeRuShift;
  uint32_t bit = 7;
  for (uint32_t nss = 0; nss <= out.numssM1; ++nss) {
    for (uint32_t ru = 0; ru < 4; ++ru) {
      if (!(out.ruMask & (1u << ru))) continue;
      uint32_t val = 0;
      for (uint32_t i = 0; i < 6; ++i) {
        if (bit / 8 >= bytes) return out;
        val >>= 1;
        val |= uint32_t((in[bit / 8] >> (bit % 8)) & 0x1) << 5;
        ++bit;
      }
      out.word[nss] |= val << (ru * 6);
    }
  }
  return out;
}
}  // namespace phydetail

// The choice: `wish` the most wanted (kPhyLegacy, kPhyHt, kPhyVht), `chains` this radio's (1 or 2), `band5` and `freq` the
// channel's. HT needs the network's HT capability and operation elements and WMM; VHT needs 5 GHz and its VHT capability and
// operation elements as well. 40 MHz needs the network's HT operation to name a secondary channel and its HT capability to allow
// 40 MHz; 80 MHz needs its VHT operation's width 1 and a centre segment. HE (wifi6-he) needs the switch, the chip's own HE
// words and the network's HE capability and operation elements, and replaces the VHT lane's width and mode with the HE ones
// when all of that holds.
inline PhyChoice phyChoose(const ScanEntry &net, uint32_t wish, uint32_t chains, bool band5, uint32_t freq,
                           const PhyWish160 &w160 = PhyWish160{}, const HeWish &whe = HeWish{})
{
  using namespace phydetail;
  PhyChoice c;
  c.phyMode = band5 ? kWmiModeLegacy5 : kWmiModeLegacy24;
  if (wish == kPhyLegacy) return c;
  if (!net.htCapSeen || !net.htOpSeen) {
    c.why = "the network sends no HT capability or operation element";
    return c;
  }
  if (!net.wmm) {
    c.why = "the network does not speak WMM (HT needs QoS)";
    return c;
  }
  const uint32_t streams = chains >= 2 ? 2 : 1;
  // ---- HT: the network's capability masked by ours
  const uint16_t apHt = get16(net.htCap);
  const uint8_t apAmpdu = net.htCap[2];
  const uint8_t *apRx = net.htCap + 3;   // the supported MCS set: the receive bitmask first
  c.kind = kPhyHt;
  c.qos = true;
  c.htCaps = apHt & uint16_t(kOwnHtCap | kDot11HtCapSmPsMask | kDot11HtCapTxStbc | kDot11HtCapRxStbcMask);
  c.maxMpdu = (1u << (13 + (apAmpdu & 3))) - 1;
  c.mpduDensity = densityUs((apAmpdu >> 2) & 7);
  c.peerFlags = kWmiPeerFlagHt;
  c.rateCaps = kWmiRcHt;
  if (apHt & kOwnHtCap & kDot11HtCapLdpc) c.peerFlags |= kWmiPeerFlagLdpc;
  if (apHt & (kDot11HtCapSgi20 | kDot11HtCapSgi40)) c.rateCaps |= kWmiRcSgi;
  if (apHt & kDot11HtCapTxStbc) {
    c.rateCaps |= kWmiRcTxStbc;
    c.peerFlags |= kWmiPeerFlagStbc;
  }
  if (apHt & kDot11HtCapRxStbcMask) {
    const uint32_t rxStbc = (uint32_t(apHt) & kDot11HtCapRxStbcMask) >> kDot11HtCapRxStbcShift;
    c.rateCaps |= rxStbc << kWmiRcRxStbcShift;
    c.peerFlags |= kWmiPeerFlagStbc;
  }
  switch (apHt & kDot11HtCapSmPsMask) {
  case kDot11HtCapSmPsStatic: c.peerFlags |= kWmiPeerFlagStaticMimoPs; break;
  case kDot11HtCapSmPsDynamic: c.peerFlags |= kWmiPeerFlagDynMimoPs; break;
  case kDot11HtCapSmPsDisabled: c.peerFlags |= kWmiPeerFlagSpatialMux; break;
  default: break;
  }
  uint32_t maxStream = 0;
  for (uint32_t i = 0; i < 8 * streams; ++i)
    if (apRx[i / 8] & (1u << (i % 8))) {
      c.htRates[c.htRateCount++] = uint8_t(i);
      maxStream = i / 8 + 1;
    }
  if (!c.htRateCount) {   // MCS 0-7 are every HT station's (the firmware refuses an HT peer without rates)
    for (uint32_t i = 0; i < 8; ++i) c.htRates[c.htRateCount++] = uint8_t(i);
    maxStream = 1;
  }
  c.nss = maxStream;
  if (apRx[1]) c.rateCaps |= kWmiRcDs;
  // 40 MHz: a secondary channel above (1) or below (3) in the HT operation, 40 MHz in the network's capability
  const uint32_t secondary = net.htOp[1] & 3;
  if ((apHt & kDot11HtCap40) && (net.htOp[1] & 0x04) && (secondary == 1 || secondary == 3)) {
    c.bw40 = true;
    c.ht40Above = secondary == 1;
    c.peerFlags |= kWmiPeerFlag40;
    c.rateCaps |= kWmiRcCw40;
    c.centerFreq = c.ht40Above ? freq + 10 : freq - 10;
  }
  c.phyMode = band5 ? (c.bw40 ? kWmiModeHt40 : kWmiModeHt20) : (c.bw40 ? kWmiModeHt40G : kWmiModeHt20G);
  if (wish < kPhyVht) return c;
  if (band5 && net.vhtCapSeen && net.vhtOpSeen) {
  // ---- VHT
  const uint32_t apVht = get32(net.vhtCap);
  const uint16_t apRxMap = get16(net.vhtCap + 4), apRxHighest = get16(net.vhtCap + 6) & 0x1fff;
  const uint16_t apTxMap = get16(net.vhtCap + 8), apTxHighest = get16(net.vhtCap + 10) & 0x1fff;
  c.kind = kPhyVht;
  c.peerFlags |= kWmiPeerFlagVht;
  c.vhtCaps = apVht;
  const uint32_t vhtAmpdu = (apVht & kDot11VhtCapAmpduMask) >> kDot11VhtCapAmpduShift;
  const uint32_t vhtMax = (1u << (13 + vhtAmpdu)) - 1;
  if (vhtMax > c.maxMpdu) c.maxMpdu = vhtMax;
  uint32_t vhtStreams = 0;
  const uint16_t rxLimited = vhtLimit(apRxMap, kOwnVhtMcsMap);
  for (unsigned s = 0; s < 8; ++s)
    if (((rxLimited >> (2 * s)) & 3) != 3) vhtStreams = s + 1;
  if (vhtStreams) c.nss = vhtStreams;
  // the wire's fields: its receive pair is the peer's transmit capability, its transmit pair the peer's receive one
  c.vhtRxMaxRate = apTxHighest;
  c.vhtRxMcs = vhtLimit(apTxMap, kOwnVhtMcsMap);
  c.vhtTxMaxRate = apRxHighest;
  c.vhtTxMcs = rxLimited;
  // The VHT operation's width: 1 = 80 MHz with its first centre segment (a channel number); 2 = 160 MHz, whose segment is the
  // 160 MHz's own centre (802.11ac); 3 = 80+80 (both segments named, which this station does not do). Without the 160 MHz wish
  // (the switch off) every width with a segment joins as 80 MHz at the segment's centre, exactly as before — a width 2 network
  // then gets the mode of an 80 MHz channel with its 160 MHz centre (the study's latent wrong-centre claim), which is what the
  // switch on replaces: width 2 becomes VHT160 where the rules allow it, else the 40 MHz below it; width 3 the same 40 MHz.
  const uint32_t width = net.vhtOp[0], seg0 = net.vhtOp[1];
  bool join80 = false, join160 = false;
  if (seg0 && width >= 1 && (width == 1 || !w160.enabled)) {
    join80 = true;
  } else if (w160.enabled && width == 2 && seg0) {
    bool spanRadar = false;
    if (w160.reg && vht160Allowed(*w160.reg, freq, 5000 + 5 * seg0, w160.validated, spanRadar)) {
      join160 = true;
      c.spanRadar = spanRadar;
    } else {
      c.why = "the network is 160 MHz wide and the domain's rules do not allow it here";
    }
  } else if (w160.enabled && width == 3) {
    c.why = "the network is 80+80 wide; this station takes the width below it";
  }
  if (join80) {
    c.bw80 = true;
    c.peerFlags |= kWmiPeerFlag80;
    c.centerFreq = 5000 + 5 * seg0;
    c.ht40Above = c.bw40 && c.ht40Above;
  } else if (join160) {
    c.bw160 = true;
    c.peerFlags |= kWmiPeerFlag160;   // 20261201-wifi-160: the firmware's WMI_PEER_160MHZ for the 160 MHz join, as the
                                      // reference sets it for bw_160 (wmi.c:2167-2168); the old code re-used the 80 MHz flag (rank 3).
    c.centerFreq = 5000 + 5 * seg0;
    c.ht40Above = c.bw40 && c.ht40Above;
  }
  c.phyMode = c.bw160 ? kWmiModeVht160 : c.bw80 ? kWmiModeVht80 : c.bw40 ? kWmiModeVht40 : kWmiModeVht20;
  } else {
    // what the VHT lane always said when it did not apply (the HT choice above stands)
    c.why = band5 ? "the network sends no VHT capability or operation element" : "VHT is 5 GHz's";
  }
  // ---- HE (wifi6-he, opt-in): the same widths and centre-frequency rules as the VHT lane, the HE capability words in the
  // peer association, the network's HE operation as the peer's heOps. Only the VHT wish (2) reaches here: an HE ask upgrades
  // the VHT lane, a HT or legacy ask is untouched.
  if (wish < kPhyVht) return c;
  if (!whe.enabled || !whe.own || !whe.own->seen) return c;
  if (!net.heCapSeen || !net.heOpSeen || net.heCapLength < kDot11HeCapMinBytes) {
    c.why = c.why[0] ? c.why : "the network sends no HE capability or operation element";
    return c;
  }
  // The chip's own words of this band, as the reference takes its band's: the two MAC words (one per 24 bits) and the PHY
  // words. A band the chip did not give HE words for stays VHT.
  const bool five = band5;
  const uint32_t macA = five ? whe.own->cap5g : whe.own->cap2g, macB = five ? whe.own->cap5gExt : whe.own->cap2gExt;
  const uint32_t *phy = five ? whe.own->phy5g : whe.own->phy2g;
  const WmiHePpe &ppet = five ? whe.own->ppet5g : whe.own->ppet2g;
  if (!macA && !macB) {
    c.why = "the chip's own HE words are silent on this band";
    return c;
  }
  // ---- the intersection of the network's MCS maps with ours (the VHT rule's, on the same 2-bit codes)
  const uint16_t ownMap = heOwnMap(chains >= 2 ? 2 : 1);
  const uint32_t apMcsAt = kDot11HeCapMacBytes + kDot11HeCapPhyBytes;
  const uint16_t apRx80 = get16(net.heCap + apMcsAt), apTx80 = get16(net.heCap + apMcsAt + 2);
  const uint16_t rx80 = vhtLimit(apRx80, ownMap), tx80 = vhtLimit(apTx80, ownMap);
  // the 160 MHz pair counts only when the network's PHY capability names 160 in 5 GHz (the first PHY byte); its maps sit
  // behind the pair under 80 MHz, and the set is 8 bytes only because the bit says so
  const bool ap160 = (net.heCap[kDot11HeCapMacBytes] & kDot11HeWidth160In5G) != 0;
  const uint16_t apRx160 = ap160 ? get16(net.heCap + apMcsAt + 4) : uint16_t(0xffffu);
  const uint16_t apTx160 = ap160 ? get16(net.heCap + apMcsAt + 6) : uint16_t(0xffffu);
  uint32_t heStreams = 0;
  for (unsigned s = 0; s < 8; ++s)
    if (((rx80 >> (2 * s)) & 3) != kDot11HeMcsNotSupported) heStreams = s + 1;
  if (!heStreams) {
    c.why = "the network and this station share no HE MCS";
    return c;
  }
  // ---- the width: the VHT operation's (a HE network of 5 GHz usually sends it), else the HE operation's own VHT-operation
  // information (P1 review: its body is the 6 fixed bytes then, when the parameters' bit 14 says so, 3 bytes — width, the
  // centre segment, the second segment's — so the **9**-byte form carries it; the old 11-byte gate refused a perfectly good
  // element. The co-hosted and 6 GHz informations sit behind it and are not this read's business). Bytes 6 and 7 are read
  // only behind that bound; a shorter body (or the bit clear) leaves the width unnamed.
  c.why = "";   // the HE lane starts clean: a VHT-era note ("the rules do not allow 160 here") says nothing about the HE join
  uint32_t heWidth = 0, heSeg0 = 0;
  if (net.vhtOpSeen && net.vhtOp[1]) {
    heWidth = net.vhtOp[0];
    heSeg0 = net.vhtOp[1];
  } else if (net.heOpLength >= kDot11HeOpVhtInfoBytes && (get32(net.heOp) & (1u << 14))) {
    heWidth = net.heOp[6];
    heSeg0 = net.heOp[7];
  } else if (five) {
    c.why = "the network names no operating width: HE joins at 20 MHz";
  }
  // ---- the width (P1 review): the selection reads the **intersection** of this chip's width bits and the network's — the
  // standard names them in PHY capability 0 of each side's capability element, and a width either side does not name is a
  // width the join does not take (the 160 branch asked the chip's bit alone; the network's own element said nothing).
  const uint8_t heWidths = uint8_t(uint8_t(phy[0]) & kDot11HeWidthMask & net.heCap[kDot11HeCapMacBytes]);
  bool heJoin80 = false, heJoin160 = false;
  // ledger 18 (2026-12-07): the reference never gates 80 MHz on this chip's HE PHY capability 0 — ath12k and mac80211 compose
  // the 80 MHz chandef from the network's VHT operation (its width and segment), and the HE width words decide only 160 MHz
  // and 80+80. This firmware's service-ready-ext word does not name 40/80 MHz in 5 GHz, so the intersection's 80 MHz bit can
  // be absent for every network; the HE join keeps the VHT lane's standing 80 MHz (`c.bw80`: that lane's width 1 or, with the
  // 160 wish off, its width 2, at the segment read above) instead of dropping the join to 20 MHz.
  if (five && heSeg0 && heWidth >= 1 && (heWidth == 1 || !whe.he160) && ((heWidths & kDot11HeWidth4080In5G) || c.bw80)) {
    heJoin80 = true;
  } else if (five && whe.he160 && heWidth == 2 && heSeg0 && (heWidths & kDot11HeWidth160In5G)) {
    bool spanRadar = false;
    if (whe.reg && vht160Allowed(*whe.reg, freq, 5000 + 5 * heSeg0, whe.validated, spanRadar)) {
      heJoin160 = true;
      c.spanRadar = spanRadar;
    } else {
      c.why = "the network is 160 MHz wide and the domain's rules do not allow it here";
    }
  } else if (five && whe.he160 && heWidth == 3) {
    c.why = "the network is 80+80 wide; this station takes the width below it";
  }
  // 2.4 GHz's 40 MHz: the HT lane's choice stands only when both HE width sets name 40 there too. And a width the bits
  // refuse is a downgrade: nothing of the VHT lane's width survives into the HE join — its 80/160 peer flag and its centre
  // are dropped and the standing width's own rebuilt (P1 review: a refused 160 kept the stale 80 MHz flag and centre the
  // VHT lane had claimed while trying the network's width 2).
  if (!five && c.bw40 && !(heWidths & kDot11HeWidth40In2G)) {
    c.bw40 = false;
    c.why = c.why[0] ? c.why : "the network and this station do not both name 40 MHz in HE on this band";
  }
  c.kind = kPhyHe;
  c.he = true;
  c.bw80 = five && heJoin80;
  c.bw160 = five && heJoin160;
  if (heJoin80) {
    c.peerFlags |= kWmiPeerFlag80;
    c.centerFreq = 5000 + 5 * heSeg0;
    c.ht40Above = c.bw40 && c.ht40Above;
  } else if (heJoin160) {
    c.peerFlags |= kWmiPeerFlag160;
    c.centerFreq = 5000 + 5 * heSeg0;
    c.ht40Above = c.bw40 && c.ht40Above;
  } else {
    c.peerFlags &= ~(kWmiPeerFlag80 | kWmiPeerFlag160);
    if (!c.bw40) c.peerFlags &= ~kWmiPeerFlag40;
    c.centerFreq = c.bw40 ? (c.ht40Above ? freq + 10 : freq - 10) : 0;   // the 40 MHz below it, else the channel's own
  }
  c.peerFlags |= kWmiPeerFlagHe;
  c.phyMode = !five ? (c.bw80 ? kWmiModeHe80G : c.bw40 ? kWmiModeHe40G : kWmiModeHe20G)
                    : c.bw160 ? kWmiModeHe160 : c.bw80 ? kWmiModeHe80 : c.bw40 ? kWmiModeHe40 : kWmiModeHe20;
  // ---- the peer association's words (the reference's: the MAC and PHY capabilities as the frame carried them, the HE
  // operation's low 24 bits — its top byte is the BSS colour — and the rate sets, 80 MHz first, 160 behind it when both speak
  // it)
  c.nss = heStreams;
  c.heCapInfo = get32(net.heCap);
  // P1 review: the MAC capability is **six** bytes (0..5), so its extension is the 16 bits at +4 — a get32 here read the
  // first two PHY bytes into the upper half of the word the firmware takes as `peer_he_cap_info_ext`.
  c.heCapInfoExt = get16(net.heCap + 4);
  for (unsigned i = 0; i < 3; ++i) c.heCapPhy[i] = get32(net.heCap + 6 + 4 * i) & (i == 2 ? 0x00ffffffu : 0xffffffffu);
  c.heOps = get32(net.heOp) & 0xffffffu;
  c.heMcsCount = 1;
  c.heMcsRx[0] = rx80;
  c.heMcsTx[0] = tx80;
  if (heJoin160 && ap160) {
    c.heMcsCount = 2;
    c.heMcsRx[1] = vhtLimit(apRx160, ownMap);
    c.heMcsTx[1] = vhtLimit(apTx160, ownMap);
  }
  const uint32_t apMcs = heMcsNssSetBytes(net.heCap[kDot11HeCapMacBytes]);
  if ((net.heCap[kDot11HeCapMacBytes + 6] & kDot11HePhyCap6PpePresent) &&
      net.heCapLength > kDot11HeCapMacBytes + kDot11HeCapPhyBytes + apMcs)
    c.hePeerPpe = hePpeUnpack(net.heCap + kDot11HeCapMacBytes + kDot11HeCapPhyBytes + apMcs,
                              net.heCapLength - kDot11HeCapMacBytes - kDot11HeCapPhyBytes - apMcs);
  // ---- our own capability, masked for the association request as the reference masks a station's: TWT ask, the width set
  // without 80+80, the beamformee sound dimensions to this radio's chains
  for (unsigned i = 0; i < 4; ++i) c.heAdvMac[i] = uint8_t(macA >> (8 * i));
  c.heAdvMac[4] = uint8_t(macB);
  c.heAdvMac[5] = uint8_t(macB >> 8);
  c.heAdvMac[0] = uint8_t((c.heAdvMac[0] & ~kDot11HeMacCap0TwtRes) | kDot11HeMacCap0TwtReq);
  uint32_t phyWords[3] = {phy[0], phy[1], phy[2]};
  for (unsigned i = 0; i < 11; ++i) c.heAdvPhy[i] = uint8_t(phyWords[i / 4] >> (8 * (i % 4)));
  const uint32_t widths = kDot11HeWidth40In2G | kDot11HeWidth4080In5G | kDot11HeWidth160In5G;
  c.heAdvPhy[0] = uint8_t(c.heAdvPhy[0] & widths & ~kDot11HeWidth80p80In5G);
  c.heAdvPhy[5] = uint8_t((c.heAdvPhy[5] & ~kDot11HePhyCap5SndDimMask) | (chains >= 2 ? 1u : 0u));
  // this station's own MCS-NSS set (its own maps, as the reference builds its advertisement from its chains): the pair under
  // 80 MHz, then the 160 pair only when the masked width set kept the 160 bit — the set is 4 or 8 bytes with it.
  c.heAdvMcsBytes = heMcsNssSetBytes(c.heAdvPhy[0]);
  const bool ownKeeps160 = (c.heAdvPhy[0] & kDot11HeWidth160In5G) != 0;
  for (unsigned i = 0; i < 2; ++i) {
    c.heAdvMcs[i] = uint8_t(ownMap >> (8 * i));
    c.heAdvMcs[2 + i] = uint8_t(ownMap >> (8 * i));
    c.heAdvMcs[4 + i] = ownKeeps160 ? uint8_t(ownMap >> (8 * i)) : uint8_t(0xffu);
    c.heAdvMcs[6 + i] = ownKeeps160 ? uint8_t(ownMap >> (8 * i)) : uint8_t(0xffu);
  }
  if (c.heAdvPhy[6] & kDot11HePhyCap6PpePresent) c.heAdvPpeBytes = hePpePack(ppet, c.heAdvPpe);
  return c;
}

inline const char *phyKindName(uint32_t kind) { return kind == kPhyHe ? "HE" : kind == kPhyVht ? "VHT" : kind == kPhyHt ? "HT" : "legacy"; }

}  // namespace pianowifi
