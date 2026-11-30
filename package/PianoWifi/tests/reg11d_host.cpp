// SPDX-License-Identifier: BSD-2-Clause-Patent
// Build: c++ -std=c++20 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -I.. reg11d_host.cpp -o /tmp/reg11d_host && /tmp/reg11d_host
// PianoWifiReg11dV1 (2026-11-30, 20261130-wifi-h06/ANALYSIS.md section 5.6, REG11D-HOST.md): the 802.11d country offload
// behind piano-wifi-reg-11d. The builders and the parser are checked against their bytes, the decision sequence against
// the shape of the behaviour (mode 1: the scan follows the association, one country change per association; mode 2: the
// scan's own Country elements vote over the distinct BSSIDs, one change per scan round), no unknown code, no repeat of
// the carried one — and the apply against the SET51 transaction both modes ride (WifiReg11d.h, WifiRegulatory.h): the
// code is queued, WMI_SET_CURRENT_COUNTRY goes out once, the firmware's regulatory event applies it into the snapshot the
// GET51 path reads, and until then nothing is acknowledged. No network identity anywhere.
#include "WifiReg11d.h"
#include <cassert>
#include <cstdio>
#include <cstring>
#include <initializer_list>

using namespace pianowifi;

namespace {

// The one structure of a built command, read back the way the firmware reads it.
bool commandIs(const uint8_t *m, uint32_t n, uint32_t id, uint32_t tag, const uint32_t *words, uint32_t count)
{
  if (n < kWmiCmdHeaderBytes || (wmiGet(m, 0) & kWmiCmdIdMask) != id) return false;
  uint32_t size = 0;
  const uint8_t *t = wmiFind(m + kWmiCmdHeaderBytes, n - kWmiCmdHeaderBytes, tag, &size);
  if (!t || size != count * 4) return false;
  for (uint32_t i = 0; i < count; ++i)
    if (wmiGet(t, i) != words[i]) return false;
  return true;
}

void putTlv(uint8_t *at, uint32_t tag, uint32_t bytes, uint32_t word0)
{
  const uint32_t header = (bytes & 0xffffu) | (tag & 0xffffu) << kWmiTlvTagShift;
  for (unsigned i = 0; i < 4; ++i) at[i] = uint8_t(header >> (8 * i));
  for (unsigned i = 0; i < 4; ++i) at[4 + i] = uint8_t(word0 >> (8 * i));
}

// ---- mode 2 (REG11D-HOST.md): the scan's frames and the vote over them ----

// One 802.11 element: the identifier, the length, the body.
uint32_t putElement(uint8_t *at, uint32_t id, const void *body, uint32_t bytes)
{
  at[0] = uint8_t(id);
  at[1] = uint8_t(bytes);
  const uint8_t *v = static_cast<const uint8_t *>(body);
  for (uint32_t i = 0; i < bytes; ++i) at[2 + i] = v[i];
  return 2 + bytes;
}

// A beacon's or a probe answer's bytes: the management header (the subtype says which), the third address, the fixed
// fields, then the elements from kDot11HeaderBytes + kDot11BeaconFixedBytes. Returns where the elements begin.
uint32_t putBeacon(uint8_t *frame, uint32_t capacity, bool probe, const uint8_t *bssid)
{
  for (uint32_t i = 0; i < capacity; ++i) frame[i] = 0;
  frame[0] = uint8_t(probe ? kDot11SubtypeProbeResponse : kDot11SubtypeBeacon);
  for (unsigned i = 0; i < 6; ++i) frame[16 + i] = bssid[i];
  return kDot11HeaderBytes + kDot11BeaconFixedBytes;
}

// A scan result's event: the management-rx header (twelve words) and the frame, read back through wmiParseMgmtRx.
uint32_t putMgmtRx(uint8_t *event, uint32_t capacity, const uint8_t *frame, uint32_t bytes, uint32_t channel)
{
  uint8_t hdr[4 * 12] = {};
  wmiPut(hdr, 0, channel);
  wmiPut(hdr, 1, 40);   // the signal-to-noise ratio
  wmiPut(hdr, 4, bytes);
  WmiWriter w;
  wmiBegin(w, event, capacity, kWmiEvtMgmtRx);
  uint8_t *h = wmiTlv(w, kWmiTagMgmtRxHeader, sizeof hdr);
  if (h)
    for (uint32_t i = 0; i < sizeof hdr; ++i) h[i] = hdr[i];
  uint8_t *a = wmiTlv(w, kWmiTagArrayByte, bytes);
  if (a)
    for (uint32_t i = 0; i < bytes; ++i) a[i] = frame[i];
  return wmiEnd(w);
}

// A frame into the list the way the driver's hook does, with the mgmt-rx event built around it.
ScanEntry *addFrame(ScanList &list, const uint8_t *frame, uint32_t bytes, uint32_t channel)
{
  uint8_t event[512];
  const uint32_t n = putMgmtRx(event, sizeof event, frame, bytes, channel);
  WmiMgmtRx rx;
  if (!n || !wmiParseMgmtRx(rx, event + kWmiCmdHeaderBytes, n - kWmiCmdHeaderBytes)) return nullptr;
  return scanAdd(list, rx);
}

// A WMI_REG_CHAN_LIST_CC answer's bytes: applied, one PHY, the alpha-2, one rule per band (the 2.4 GHz band 2400-2484,
// the 5 GHz band the span given) — what the SET51 transaction's turn waits for.
uint32_t putRegEvent(uint8_t *event, uint32_t capacity, char a, char b, uint32_t start5, uint32_t end5)
{
  WmiWriter w;
  wmiBegin(w, event, capacity, kWmiEvtRegChanListCc);
  uint8_t *fixed = wmiStruct(w, kWmiTagRegChanListCcEvent, kRegEventWords);
  if (fixed) {
    wmiPut(fixed, 0, 0);                                   // status: applied
    wmiPut(fixed, 1, 0);                                   // the sole PHY
    wmiPut(fixed, 2, countryAlpha2Word(uint8_t(a), uint8_t(b)));
    wmiPut(fixed, 3, 1);                                   // one radio
    wmiPut(fixed, 12, 1);                                  // one 2.4 GHz rule
    wmiPut(fixed, 13, 1);                                  // one 5 GHz rule
  }
  uint8_t *rules = wmiTlv(w, kWmiTagArrayStruct, 2 * (kWmiTlvHeaderBytes + kRegRuleWords * 4));
  if (rules) {
    putTlv(rules, kWmiTagRegRule, kRegRuleWords * 4, 2400 | 2484u << 16);
    wmiPut(rules + kWmiTlvHeaderBytes, 1, 20 | 20u << 16);
    uint8_t *r5 = rules + kWmiTlvHeaderBytes + kRegRuleWords * 4;
    putTlv(r5, kWmiTagRegRule, kRegRuleWords * 4, start5 | end5 << 16);
    wmiPut(r5 + kWmiTlvHeaderBytes, 1, 40 | 23u << 16);
  }
  return wmiEnd(w);
}

void testServiceBit()
{
  uint32_t bitmap[4] = {};
  assert(!wmiServiceSeen(nullptr, kWmiService11dOffload));
  assert(!wmiServiceSeen(bitmap, kWmiService11dOffload));   // absent: bit 118 is word 3, bit 22
  bitmap[3] = 1u << 22;
  assert(wmiServiceSeen(bitmap, kWmiService11dOffload));
  assert(!wmiServiceSeen(bitmap, kWmiService11dOffload + 1));
  assert(!wmiServiceSeen(bitmap, 128));   // the bitmap is four words: nothing beyond it is believed
  // a neighbour bit does not answer (118 and 22 in one word)
  bitmap[3] = 1u << 21;
  assert(!wmiServiceSeen(bitmap, kWmiService11dOffload));
}

void testBuilders()
{
  WmiWriter w;
  uint8_t b[64];
  const uint32_t start = wmiBuild11dScanStart(w, b, sizeof b, 3, kReg11dScanPeriodMs);
  const uint32_t startWords[3] = {3, kReg11dScanPeriodMs, 0};
  assert(commandIs(b, start, kWmiCmd11dScanStart, kWmiTag11dScanStartCmd, startWords, 3));
  const uint32_t stop = wmiBuild11dScanStop(w, b, sizeof b, 3);
  const uint32_t stopWords[1] = {3};
  assert(commandIs(b, stop, kWmiCmd11dScanStop, kWmiTag11dScanStopCmd, stopWords, 1));
  // a command does not fit a buffer that cannot hold its header, and the writer says so (a zero length)
  assert(wmiBuild11dScanStart(w, b, 3, 0, kReg11dScanPeriodMs) == 0);
}

void testParseEvent()
{
  uint8_t p[16];
  putTlv(p, kWmiTag11dNewCountryEvent, 4, countryAlpha2Word('S', 'G'));
  uint16_t c = 0;
  assert(wmiParse11dNewCountry(c, p, 8) && c == countryAlpha2Word('S', 'G'));
  // the same two characters, kept as the regulatory event's country word keeps them
  assert(uint8_t(c) == 'S' && uint8_t(c >> 8) == 'G');
  // a truncated event is not read
  assert(!wmiParse11dNewCountry(c, p, 3));
  // another event's tag is not read
  putTlv(p, kWmiTagRegChanListCcEvent, 4, countryAlpha2Word('C', 'N'));
  assert(!wmiParse11dNewCountry(c, p, 8));
}

void testAssociation()
{
  // mode 0: today's behaviour exactly — no 11d command, whatever the firmware advertises
  Reg11d off;
  off.mode = kReg11dModeOff;
  off.service = true;
  assert(off.association(true) == kReg11dActNone && off.association(false) == kReg11dActNone);
  assert(off.starts == 0 && off.stops == 0);
  // the service bit absent: no scan (the firmware cannot do the offload)
  Reg11d ns;
  ns.mode = kReg11dModeOn;
  assert(ns.association(true) == kReg11dActNone && ns.starts == 0);
  // the bit arrives (the service-ready event is read at the pass's begin, before any association): the next association
  // starts the scan; the one that was already up does not start it late
  ns.service = true;
  assert(ns.association(true) == kReg11dActNone && ns.starts == 0);
  assert(ns.association(false) == kReg11dActNone && ns.stops == 0);
  assert(ns.association(true) == kReg11dActStart && ns.starts == 1);
  // steady up: nothing; the end stops; a second end does not
  assert(ns.association(true) == kReg11dActNone);
  assert(ns.association(false) == kReg11dActStop && ns.stops == 1);
  assert(ns.association(false) == kReg11dActNone && ns.stops == 1);
  // the next association starts its own
  assert(ns.association(true) == kReg11dActStart && ns.starts == 2);
  // a new pass: the firmware instance (and its scan state) is gone; the new association starts its own
  Reg11d p;
  p.mode = kReg11dModeOn;
  p.service = true;
  assert(p.association(true) == kReg11dActStart);
  p.queued();
  p.association(false);
  p.passBegin();
  assert(!p.scan && !p.station && !p.once && !p.watching && !p.voteDue && p.code == 0);
  assert(p.association(true) == kReg11dActStart && p.starts == 2);
}

void testNewCountry()
{
  const uint16_t cn = countryAlpha2Word('C', 'N'), sg = countryAlpha2Word('S', 'G'), us = countryAlpha2Word('U', 'S');
  // not an ISO 3166-1 alpha-2 code: never applied, the fallback stands
  Reg11d s;
  s.mode = kReg11dModeOn;
  assert(s.newCountry(countryAlpha2Word('1', 'A'), 0, true) == kReg11dInvalid && s.invalid == 1 && s.events == 1);
  assert(s.newCountry(countryAlpha2Word('s', 'G'), 0, true) == kReg11dInvalid);
  assert(s.newCountry(countryAlpha2Word('X', 'X'), 0, true) == kReg11dInvalid);   // X is no first letter of a code
  assert(s.newCountry(0, 0, true) == kReg11dInvalid);
  assert(s.refused == 4);
  // the carried country is not applied again
  Reg11d t;
  t.mode = kReg11dModeOn;
  assert(t.newCountry(cn, cn, true) == kReg11dSame && t.same == 1);
  assert(t.newCountry(sg, sg, true) == kReg11dSame);
  // a valid, new code with the SET51 machinery on: queued (the receipt decides Applied)
  assert(s.newCountry(sg, cn, true) == kReg11dOk && s.code == sg);
  // the association's one change is spent: a second, different code of the same association waits
  assert(s.newCountry(us, sg, true) == kReg11dOnce && s.onceCount == 1);
  // without the SET51 machinery there is nothing to carry the code, and the attempt was still spent
  Reg11d u;
  u.mode = kReg11dModeOn;
  assert(u.association(true) == kReg11dActNone);   // up (no service bit yet: no scan), the association lives
  assert(u.newCountry(sg, cn, false) == kReg11dNoRegSet && u.noRegSet == 1);
  assert(u.newCountry(us, cn, true) == kReg11dOnce);
  // the end of the association gives the next one its change back
  u.association(false);
  assert(u.association(true) == kReg11dActNone);
  assert(u.newCountry(us, cn, true) == kReg11dOk);
}

void testTransaction()
{
  const uint16_t cn = countryAlpha2Word('C', 'N'), sg = countryAlpha2Word('S', 'G');
  // The apply rides the opt-in SET51 transaction: the code is queued on the publication, the turn sends
  // WMI_SET_CURRENT_COUNTRY once, and the firmware's regulatory event applies it into the snapshot.
  RegulatoryPublication pub;
  const uint64_t gen = pub.begin();
  Reg11d s;
  s.mode = kReg11dModeOn;
  assert(s.newCountry(sg, cn, true) == kReg11dOk);
  pub.requestCountry(sg, 1000, s.receipt);
  assert(s.receipt == CountrySetResult::Pending);
  s.queued();
  assert(s.watching && s.watchTurn() == 0);
  uint32_t sends = 0;
  uint16_t sent = 0;
  auto send = [&](uint16_t c) { ++sends; sent = c; return 1; };
  assert(pub.countryTurn(gen, 1000, send));   // the turn sends and the transaction stays out for the firmware's answer
  assert(sends == 1 && sent == sg);
  assert(pub.countryTurn(gen, 1000, send));   // still outstanding: no second send
  assert(sends == 1);
  // an event of another country does not finish it, and nothing is acknowledged
  RegDomain wrong;
  wrong.alpha2[0] = 'C';
  wrong.alpha2[1] = 'N';
  assert(!pub.acceptCountryEvent(gen, wrong, 1100));
  assert(s.watchTurn() == 0 && s.applied == 0);
  // the firmware's answer applies the code: the receipt says Applied, and the event's domain is published (what the
  // driver's onCountryEvent does: accept, then update with the rebuilt channel list) — the snapshot carries SG
  RegDomain answer;
  answer.alpha2[0] = 'S';
  answer.alpha2[1] = 'G';
  answer.status = 0;
  assert(pub.acceptCountryEvent(gen, answer, 1200));
  assert(s.watchTurn() == 1);
  assert(s.applied == 1 && s.last == sg && s.refused == 0);
  ChanList list;
  pub.update(gen, answer, list);
  const RegulatorySnapshot &snap = pub.snapshot();
  assert(snap.valid && snap.country[0] == 'S' && snap.country[1] == 'G');
  assert(s.watchTurn() == 0);   // nothing outstanding any more
  // the transaction is done: a further turn sends nothing
  assert(!pub.countryTurn(gen, 1300, [](uint16_t) { return 1; }));

  // a rejection finishes the transaction without applying: the carried country stands
  RegulatoryPublication rej;
  const uint64_t rgen = rej.begin();
  Reg11d f;
  f.mode = kReg11dModeOn;
  const uint16_t us = countryAlpha2Word('U', 'S');
  assert(f.newCountry(us, cn, true) == kReg11dOk);
  rej.requestCountry(us, 2000, f.receipt);
  f.queued();
  assert(rej.countryTurn(rgen, 2000, [](uint16_t) { return 1; }));
  RegDomain rejected;
  rejected.alpha2[0] = 'U';
  rejected.alpha2[1] = 'S';
  rejected.status = 1;
  assert(!rej.acceptCountryEvent(rgen, rejected, 2200));
  assert(f.watchTurn() == 2);
  assert(f.applied == 0 && f.refused == 1 && f.failed == 1);
  assert(!rej.snapshot().valid);   // nothing replaced the board default (CN)

  // the publication's own expiry caps the wait
  RegulatoryPublication slow;
  const uint64_t sgen = slow.begin();
  Reg11d w;
  w.mode = kReg11dModeOn;
  assert(w.newCountry(sg, cn, true) == kReg11dOk);
  slow.requestCountry(sg, 3000, w.receipt);
  w.queued();
  assert(slow.countryTurn(sgen, 3000, [](uint16_t) { return 1; }));
  assert(w.watchTurn() == 0);
  assert(!slow.countryTurn(sgen, 3000 + kCountrySetTimeoutMs, [](uint16_t) { return 1; }));   // the expiry ends it
  assert(w.receipt == CountrySetResult::Timeout);
  assert(w.watchTurn() == 2 && w.refused == 1 && w.failed == 1);
}

// The answer the SET51 transaction waits for is the firmware's own regulatory event, read validated, exactly as the
// opt-in country change reads it: build the event's bytes, parse, accept, rebuild the channel list from it.
void testAnswerPath()
{
  const uint16_t sg = countryAlpha2Word('S', 'G');
  uint8_t event[128] = {};
  WmiWriter w;
  wmiBegin(w, event, sizeof event, kWmiEvtRegChanListCc);
  uint8_t *fixed = wmiStruct(w, kWmiTagRegChanListCcEvent, kRegEventWords);
  if (fixed) {
    wmiPut(fixed, 0, 0);                                   // status: applied
    wmiPut(fixed, 1, 0);                                   // the sole PHY
    wmiPut(fixed, 2, sg);                                  // the code, the two characters in the low half
    wmiPut(fixed, 3, 1);                                   // one radio
    wmiPut(fixed, 12, 1);                                  // one 2.4 GHz rule
    wmiPut(fixed, 13, 1);                                  // one 5 GHz rule
  }
  uint8_t *rules = wmiTlv(w, kWmiTagArrayStruct, 2 * (kWmiTlvHeaderBytes + kRegRuleWords * 4));
  if (rules) {
    putTlv(rules, kWmiTagRegRule, kRegRuleWords * 4, 2400 | 2484u << 16);                        // the 2.4 GHz band's rule, word 0
    wmiPut(rules + kWmiTlvHeaderBytes, 1, 20 | 20u << 16);                    // 20 MHz wide, up to 20 dBm
    uint8_t *r5 = rules + kWmiTlvHeaderBytes + kRegRuleWords * 4;
    putTlv(r5, kWmiTagRegRule, kRegRuleWords * 4, 5150 | 5850u << 16);                           // the 5 GHz band's rule: SG's reach
    wmiPut(r5 + kWmiTlvHeaderBytes, 1, 40 | 23u << 16);
  }
  const uint32_t length = wmiEnd(w);
  RegDomain domain;
  assert(regParseValidated(domain, event + kWmiCmdHeaderBytes, length - kWmiCmdHeaderBytes, false));
  assert(domain.alpha2[0] == 'S' && domain.alpha2[1] == 'G' && domain.status == 0);

  // the whole leg: queue, send, the answer applies, the snapshot and its channel list follow
  RegulatoryPublication pub;
  const uint64_t gen = pub.begin();
  Reg11d s;
  s.mode = kReg11dModeOn;
  const uint16_t cn = countryAlpha2Word('C', 'N');
  assert(s.newCountry(sg, cn, true) == kReg11dOk);
  pub.requestCountry(sg, 1000, s.receipt);
  s.queued();
  assert(pub.countryTurn(gen, 1000, [](uint16_t) { return 1; }));
  assert(pub.acceptCountryEvent(gen, domain, 1100));
  ChanList list;
  chanListBuild(list, domain, true, true);
  pub.update(gen, domain, list);
  assert(s.watchTurn() == 1 && s.applied == 1 && s.last == sg);
  const RegulatorySnapshot &snap = pub.snapshot();
  assert(snap.valid && snap.country[0] == 'S' && snap.country[1] == 'G');
  assert(snap.count == list.count);
  // the applied country's channels are the snapshot's: SG reaches 5 GHz 100-144 (CN does not — the point of the offload)
  bool has100 = false, has149 = false;
  for (uint32_t i = 0; i < snap.count; ++i) {
    if (snap.channels[i].frequency == 5500) has100 = true;
    if (snap.channels[i].frequency == 5745) has149 = true;
  }
  assert(has100 && has149);
}

// Mode 2's parser side (REG11D-HOST.md): the Country element (id 7) out of the frame body's IE walk into the ScanEntry,
// the triplets not breaking the walk, a truncated element ending it, and the list keeping one entry (one vote) per BSSID.
void testParseCountry()
{
  const uint8_t ap[6] = {0x02, 0x11, 0x22, 0x33, 0x44, 0x55};
  uint8_t frame[160];
  ScanList list;

  // a beacon of SG: the name, the Country element (alpha-2, the environment octet, two triplets), the channel — the walk
  // runs on past the Country element and everything after it is still believed
  uint32_t at = putBeacon(frame, sizeof frame, false, ap);
  at += putElement(frame + at, kDot11ElementSsid, "net", 3);
  const uint8_t sgCountry[7] = {'S', 'G', 0x05, 1, 13, 20, 36};   // the first triplet's 1-13 at most 20 dBm, cut short
  at += putElement(frame + at, kDot11ElementCountry, sgCountry, sizeof sgCountry);
  const uint8_t ch36[1] = {36};
  at += putElement(frame + at, kDot11ElementDsParams, ch36, 1);
  ScanEntry *e = addFrame(list, frame, at, 5180);
  assert(e && e->countrySeen && e->country[0] == 'S' && e->country[1] == 'G');
  assert(e->ssidLength == 3 && e->ssid[0] == 'n' && e->ssid[2] == 't');
  assert(e->channel == 36 && e->freq == 5180 && e->beacons == 1);

  // the same network's probe answer, another channel, carrying US: still one entry (one BSSID, one vote), and the newest
  // frame's element stands
  uint32_t p = putBeacon(frame, sizeof frame, true, ap);
  const uint8_t usCountry[3] = {'U', 'S', 0x01};
  p += putElement(frame + p, kDot11ElementCountry, usCountry, sizeof usCountry);
  const uint8_t ch100[1] = {100};
  p += putElement(frame + p, kDot11ElementDsParams, ch100, 1);
  e = addFrame(list, frame, p, 5500);
  assert(e && list.count == 1 && e->probes == 1 && e->beacons == 1);
  assert(e->countrySeen && e->country[0] == 'U' && e->country[1] == 'S');
  assert(e->channel == 100 && e->freq == 5500);

  // a Country element that runs past the frame ends the walk: it is not believed and nothing after it either
  uint32_t t = putBeacon(frame, sizeof frame, false, ap);
  t += putElement(frame + t, kDot11ElementSsid, "net", 3);
  const uint32_t elementAt = t;
  const uint8_t longCountry[12] = {'D', 'E', 0x05, 1, 13, 20, 36, 4, 23, 100, 8, 23};
  t += putElement(frame + t, kDot11ElementCountry, longCountry, sizeof longCountry);
  const uint8_t ch64[1] = {64};
  t += putElement(frame + t, kDot11ElementDsParams, ch64, 1);   // past the frame's declared end: never believed
  ScanList cut;
  e = addFrame(cut, frame, elementAt + 6, 5280);   // the frame ends inside the Country element's body
  assert(e && cut.count == 1 && e->ssidLength == 3);
  assert(!e->countrySeen);                         // the element was not believed
  assert(e->channel == 0);                         // and nothing after it either
  ScanList whole;
  e = addFrame(whole, frame, t, 5280);             // the whole element is another matter
  assert(e && e->countrySeen && e->country[0] == 'D' && e->country[1] == 'E' && e->channel == 64);

  // a Country element too short for the alpha-2 plus the environment octet is skipped, the walk goes on
  uint32_t s = putBeacon(frame, sizeof frame, false, ap);
  const uint8_t stub[2] = {'F', 'R'};
  s += putElement(frame + s, kDot11ElementCountry, stub, sizeof stub);
  const uint8_t ch6[1] = {6};
  s += putElement(frame + s, kDot11ElementDsParams, ch6, 1);
  ScanList shortList;
  e = addFrame(shortList, frame, s, 2437);
  assert(e && !e->countrySeen && e->channel == 6);

  // a frame that is no beacon or probe answer of ours is no scan result
  frame[0] = kDot11FcTypeManagement | 0x10;   // a management subtype that is neither
  ScanList no;
  assert(!addFrame(no, frame, 60, 2412) && no.count == 0);
}

// The vote (REG11D-HOST.md): the majority of the distinct BSSIDs that carry an eligible code, at least two of them; no
// country element, XX/ZZ and any non-ISO code do not vote and take no place in the count; a tie decides nothing.
void testVote()
{
  const uint16_t sg = countryAlpha2Word('S', 'G'), us = countryAlpha2Word('U', 'S');
  auto list = [&](std::initializer_list<const char *> codes) {
    ScanList l;
    for (const char *code : codes) {
      ScanEntry &e = l.entries[l.count++];
      e.bssid[0] = uint8_t(l.count);   // the list keeps one entry per BSSID; the vote never reads the address anyway
      e.bssid[1] = 0x42;
      if (code) {
        e.country[0] = code[0];
        e.country[1] = code[1];
        e.countrySeen = true;
      }
    }
    return l;
  };
  assert(reg11dVote(list({})) == 0);                    // no networks: no decision
  assert(reg11dVote(list({"SG"})) == 0);                // a lone access point is never trusted
  assert(reg11dVote(list({"SG", nullptr})) == 0);       // one voter of two: no majority of at least two
  assert(reg11dVote(list({"SG", "SG"})) == sg);         // two agree: the decision
  assert(reg11dVote(list({"SG", "US"})) == 0);          // a tie decides nothing (the carried country stands)
  assert(reg11dVote(list({"SG", "SG", "US"})) == sg);   // the majority of those that vote
  assert(reg11dVote(list({"US", "SG", "US"})) == us);
  assert(reg11dVote(list({"SG", "SG", "US", "US"})) == 0);              // two and two: still a tie
  assert(reg11dVote(list({"SG", "SG", "US", "JP"})) == 0);              // two of four is no majority
  assert(reg11dVote(list({"SG", "SG", "SG", "US"})) == sg);             // three of four is
  // XX/ZZ and non-ISO codes are dropped before the count: they neither vote nor widen the majority
  assert(reg11dVote(list({"SG", "SG", "XX"})) == sg);
  assert(reg11dVote(list({"SG", "SG", "ZZ"})) == sg);
  assert(reg11dVote(list({"SG", "SG", "1A"})) == sg);
  assert(reg11dVote(list({"XX", "XX", "ZZ"})) == 0);                  // nothing eligible: no decision
  assert(reg11dVote(list({"SG", "SG", nullptr, nullptr, nullptr})) == sg);   // networks without the element do not count
}

// Mode 2's apply (REG11D-HOST.md): the voted code rides the same SET51 transaction the mode-1 event uses, one change per
// scan round, the refusals keep their counters, and the sysctl line shows the host's decision.
void testHostRound()
{
  const uint16_t cn = countryAlpha2Word('C', 'N'), sg = countryAlpha2Word('S', 'G'), us = countryAlpha2Word('U', 'S');
  const uint8_t a[6] = {1, 0x42, 3, 4, 5, 6}, b[6] = {2, 0x42, 3, 4, 5, 6}, c[6] = {3, 0x42, 3, 4, 5, 6};
  ScanList votes;
  for (const uint8_t *who : {a, b, c}) {
    ScanEntry &e = votes.entries[votes.count++];
    for (unsigned k = 0; k < 6; ++k) e.bssid[k] = who[k];
    e.countrySeen = who != c;   // a and b carry SG, c carries nothing
    if (e.countrySeen) {
      e.country[0] = 'S';
      e.country[1] = 'G';
    }
  }
  assert(reg11dVote(votes) == sg);

  // the round ends, the vote produces SG, the SET51 transaction carries it, the firmware's answer applies it
  Reg11d s;
  s.mode = kReg11dModeHost;
  s.roundComplete();
  assert(s.rounds == 1 && s.voteDue && !s.once);
  const uint16_t voted = reg11dVote(votes);
  assert(voted == sg);
  ++s.votes;
  assert(s.newCountry(voted, cn, true) == kReg11dOk);
  RegulatoryPublication pub;
  const uint64_t gen = pub.begin();
  pub.requestCountry(sg, 1000, s.receipt);
  assert(s.receipt == CountrySetResult::Pending);
  s.queued();
  uint32_t sends = 0;
  uint16_t sent = 0;
  auto send = [&](uint16_t code) {
    ++sends;
    sent = code;
    return 1;
  };
  assert(pub.countryTurn(gen, 1000, send));
  assert(sends == 1 && sent == sg);
  assert(pub.countryTurn(gen, 1000, send) && sends == 1);   // still out: no second WMI_SET_CURRENT_COUNTRY
  // until the answer applies it, nothing is acknowledged and the carried country stands
  RegDomain wrong;
  wrong.alpha2[0] = 'C';
  wrong.alpha2[1] = 'N';
  assert(!pub.acceptCountryEvent(gen, wrong, 1100));
  assert(s.watchTurn() == 0 && s.applied == 0 && !pub.snapshot().valid);
  RegDomain answer;
  answer.alpha2[0] = 'S';
  answer.alpha2[1] = 'G';
  answer.status = 0;
  assert(pub.acceptCountryEvent(gen, answer, 1200));
  assert(s.watchTurn() == 1 && s.applied == 1 && s.last == sg);
  // the answer's event read validated and rebuilt into the snapshot's channel list, exactly as the driver does
  uint8_t evSg[128], evCn[128];
  const uint32_t sgLen = putRegEvent(evSg, sizeof evSg, 'S', 'G', 5150, 5850);
  const uint32_t cnLen = putRegEvent(evCn, sizeof evCn, 'C', 'N', 5150, 5350);
  RegDomain sgDomain, cnDomain;
  assert(regParseValidated(sgDomain, evSg + kWmiCmdHeaderBytes, sgLen - kWmiCmdHeaderBytes, false));
  assert(regParseValidated(cnDomain, evCn + kWmiCmdHeaderBytes, cnLen - kWmiCmdHeaderBytes, false));
  ChanList list;
  chanListBuild(list, sgDomain, true, true);
  pub.update(gen, sgDomain, list);
  const RegulatorySnapshot &snap = pub.snapshot();
  assert(snap.valid && snap.country[0] == 'S' && snap.country[1] == 'G' && snap.count == list.count);
  bool has100 = false;
  for (uint32_t i = 0; i < snap.count; ++i) has100 = has100 || snap.channels[i].frequency == 5500;
  assert(has100);   // SG reaches 5 GHz 100-144 — the point of the offload

  // CN's answer would not reach those channels: the board default hides them (why the vote exists)
  RegulatoryPublication cnPub;
  const uint64_t cgen = cnPub.begin();
  ChanList cnList;
  chanListBuild(cnList, cnDomain, true, true);
  cnPub.update(cgen, cnDomain, cnList);
  bool cnHas100 = false;
  const RegulatorySnapshot &cnSnap = cnPub.snapshot();
  for (uint32_t i = 0; i < cnSnap.count; ++i) cnHas100 = cnHas100 || cnSnap.channels[i].frequency == 5500;
  assert(!cnHas100);

  // the next round's completion returns the change; the vote then says SG again, which the snapshot now carries: same
  s.roundComplete();
  assert(s.rounds == 2 && s.voteDue && !s.once);
  assert(reg11dVote(votes) == sg);
  assert(s.newCountry(sg, sg, true) == kReg11dSame && s.same == 1);

  // one change per round: a second code of the same round waits (the vote is spent with the first attempt)
  s.roundComplete();
  assert(s.rounds == 3 && s.voteDue);
  assert(s.newCountry(us, sg, true) == kReg11dOk && s.once);
  assert(s.newCountry(countryAlpha2Word('J', 'P'), sg, true) == kReg11dOnce && s.onceCount == 1);

  // the refusals keep their counters, the sysctl line shows the host's decision and the last applied code
  Reg11d off;
  off.mode = kReg11dModeHost;
  off.roundComplete();
  assert(off.newCountry(sg, cn, false) == kReg11dNoRegSet && off.noRegSet == 1 && off.refused == 1);
  RegulatoryPublication busy;
  busy.begin();
  CountrySetResult first = CountrySetResult::Cancelled;
  busy.requestCountry(sg, 1000, first);
  assert(first == CountrySetResult::Pending);
  Reg11d bd;
  bd.mode = kReg11dModeHost;
  assert(bd.newCountry(us, cn, true) == kReg11dOk);
  busy.requestCountry(us, 1100, bd.receipt);
  assert(bd.receipt == CountrySetResult::Busy);
  ++bd.busy;
  ++bd.refused;
  assert(bd.busy == 1);

  // the firmware's event plays no part in mode 2 (the mode gate is the caller's); the state line tells the modes apart
  Reg11d host;
  host.mode = kReg11dModeHost;
  host.rounds = 2;
  host.votes = 1;
  host.applied = 1;
  host.last = sg;
  char line[1024];
  size_t n = host.format(line, sizeof line);
  assert(n == strlen(line));
  assert(strstr(line, "PianoWifiReg11dV1 mode 2 ") == line);
  assert(strstr(line, "applied 1") && strstr(line, "last SG rounds 2 votes 1"));
  for (const char *p = line; *p; ++p) assert(*p != ':');   // no address-like text: only the two letters name a country
}

// REG11D-RESET.md: piano-wifi-reg-11d=2 with neither piano-wifi-reg-set nor piano-wifi-reg-snap. startLadder allocates
// the publication's lock only under reg-snap (gArgs.regSnap ? IOLockAlloc() : nullptr) and reg-set implies reg-snap
// (countrySetEnabled), so the installed args leave gRegulatoryLock NULL — and reg11dApply's first statement was
// IOLockLock(NULL), the data abort ~20 s after boot. The guard's decision, host-side, with the lock exactly as the
// kext has it: a NULL lock counts the vote (newCountry against no carried country, the setting off) and nothing else
// happens — no lock take, no publication, no WMI, no receipt.
void testApplyNoLock()
{
  const uint16_t sg = countryAlpha2Word('S', 'G');
  ScanList votes;
  for (const uint8_t who : {uint8_t(1), uint8_t(2)}) {   // two BSSIDs carry SG: the vote decides
    ScanEntry &e = votes.entries[votes.count++];
    e.bssid[0] = who;
    e.bssid[1] = 0x42;
    e.countrySeen = true;
    e.country[0] = 'S';
    e.country[1] = 'G';
  }
  assert(reg11dVote(votes) == sg);

  // reg11dApply's shape, with the lock and the publication as parameters: the kext's gRegulatoryLock/gRegulatory are
  // allocated together (startLadder) or not at all, so a NULL lock means both are absent.
  uint32_t lockTakes = 0;
  Reg11d s;
  s.mode = kReg11dModeHost;
  auto apply = [&](Reg11d &st, void *lock, RegulatoryPublication *pub, bool regSet, uint16_t country) {
    if (!lock) return st.newCountry(country, 0, false);   // the guard: count and stop, before any lock
    ++lockTakes;
    uint16_t current = 0;
    const RegulatorySnapshot &snap = pub->snapshot();
    if (snap.valid) current = countryAlpha2Word(uint8_t(snap.country[0]), uint8_t(snap.country[1]));
    const Reg11dRefusal want = st.newCountry(country, current, regSet);
    if (want != kReg11dOk) return want;
    ++lockTakes;
    st.receipt = CountrySetResult::Cancelled;
    pub->requestCountry(country, 1000, st.receipt);
    if (st.receipt != CountrySetResult::Pending) {
      ++st.busy;
      ++st.refused;
      return kReg11dBusy;
    }
    st.queued();
    return want;
  };

  // mode 2, reg-set=0 reg-snap=0 (the installed args): the vote is counted, nothing else happens
  void *lock = nullptr;   // gRegulatoryLock as startLadder left it
  s.roundComplete();
  const uint16_t voted = reg11dVote(votes);
  assert(voted == sg);
  ++s.votes;
  assert(apply(s, lock, nullptr, false, voted) == kReg11dNoRegSet);
  assert(lockTakes == 0);   // the guard returned before the first IOLockLock
  assert(s.events == 1 && s.votes == 1 && s.noRegSet == 1 && s.refused == 1);
  assert(s.receipt == CountrySetResult::Cancelled && !s.watching && s.last == 0);
  // the second round re-arms the one change and counts the refusal again
  s.roundComplete();
  assert(!s.once && s.rounds == 2);
  ++s.votes;
  assert(apply(s, lock, nullptr, false, sg) == kReg11dNoRegSet);
  assert(s.noRegSet == 2 && s.votes == 2);
  // the sysctl line: the refusal counted, nothing applied
  char line[1024];
  s.format(line, sizeof line);
  assert(strstr(line, "reg-set-off 2") && strstr(line, "last none"));
  assert(strstr(line, "rounds 2 votes 2"));

  // mode 2, reg-set=1 reg-snap=1 (the regset control boot's args): the lock and the publication exist, the voted code
  // rides the SET51 transaction and the firmware's answer applies it — today's behaviour, unchanged
  RegulatoryPublication on;
  uint64_t gen = on.begin();
  Reg11d t;
  t.mode = kReg11dModeHost;
  t.roundComplete();
  ++t.votes;
  assert(apply(t, &gen, &on, true, reg11dVote(votes)) == kReg11dOk);
  assert(lockTakes == 2 && t.receipt == CountrySetResult::Pending && t.watching);
  uint32_t sends = 0;
  auto send = [&](uint16_t) { ++sends; return 1; };
  assert(on.countryTurn(gen, 1000, send) && sends == 1);   // one WMI_SET_CURRENT_COUNTRY
  RegDomain answer;
  answer.alpha2[0] = 'S';
  answer.alpha2[1] = 'G';
  answer.status = 0;
  assert(on.acceptCountryEvent(gen, answer, 1200));
  ChanList applied;   // the driver's onCountryEvent: accept, then update with the rebuilt channel list
  chanListBuild(applied, answer, true, true);
  assert(on.update(gen, answer, applied));
  assert(t.watchTurn() == 1 && t.applied == 1 && t.last == sg);
  // the next round votes SG again, now the carried country: refused as today
  t.roundComplete();
  ++t.votes;
  assert(apply(t, &gen, &on, true, sg) == kReg11dSame && t.same == 1);

  // mode 0: no caller reaches the apply (reg11dTurn returns, the event hook is gated to mode 1) — nothing ran
  Reg11d off;
  off.mode = kReg11dModeOff;
  assert(off.rounds == 0 && off.votes == 0 && off.events == 0 && off.refused == 0 && off.last == 0);
  char line0[1024];
  (void)off.format(line0, sizeof line0);
  assert(strstr(line0, "PianoWifiReg11dV1 mode 0 ") == line0 && strstr(line0, "rounds 0 votes 0"));
}

void testFormat()
{
  Reg11d s;
  s.mode = kReg11dModeOn;
  s.service = true;
  char line[1024];
  size_t n = s.format(line, sizeof line);
  assert(n == strlen(line));
  assert(strstr(line,
                "PianoWifiReg11dV1 mode 1 service 1 no-service 0 up 0 down 0 scan-start 0 scan-stop 0 events 0 applied "
                "0 refused 0") == line);
  assert(strstr(line, "invalid 0 same 0 once 0 reg-set-off 0 busy 0 failed 0 last none"));
  // the firmware without the 11d-offload bit: the sticky no-service flag reads 1 in the state line
  Reg11d ns;
  ns.mode = kReg11dModeOn;
  ns.noService = true;
  n = ns.format(line, sizeof line);
  assert(strstr(line, "mode 1 service 0 no-service 1 up 0"));
  // a small association: one scan, one event, one applied code, one end
  assert(s.association(true) == kReg11dActStart);
  const uint16_t sg = countryAlpha2Word('S', 'G');
  assert(s.newCountry(sg, countryAlpha2Word('C', 'N'), true) == kReg11dOk);
  s.queued();
  s.receipt = CountrySetResult::Applied;
  assert(s.watchTurn() == 1);
  s.association(false);
  n = s.format(line, sizeof line);
  assert(n == strlen(line) && n < sizeof line);
  assert(strstr(line, "up 1 down 1 scan-start 1 scan-stop 1 events 1 applied 1 refused 0"));
  assert(strstr(line, "last SG"));
  // refusals keep their own words
  Reg11d r;
  r.mode = kReg11dModeOn;
  (void)r.newCountry(countryAlpha2Word('1', 'A'), 0, true);
  (void)r.newCountry(countryAlpha2Word('C', 'N'), countryAlpha2Word('C', 'N'), true);
  (void)r.newCountry(countryAlpha2Word('S', 'G'), countryAlpha2Word('C', 'N'), false);
  n = r.format(line, sizeof line);
  assert(strstr(line, "events 3 applied 0 refused 3 invalid 1 same 1 once 0 reg-set-off 1"));
  assert(strstr(line, "last none"));
  // a short buffer: truncated, NUL-terminated, never past capacity
  char small[48];
  memset(small, 'x', sizeof small);
  n = r.format(small, sizeof small);
  assert(n == sizeof small - 1 && small[sizeof small - 1] == 0);
  char one[1] = {'x'};
  assert(r.format(one, 1) == 0 && one[0] == 0);
  assert(r.format(nullptr, 0) == 0);
  // no address-like text can appear: only digits, letters and the separators of the format
  for (const char *p = line; *p; ++p) assert(*p != ':');
}

}  // namespace

int main()
{
  testServiceBit();
  testBuilders();
  testParseEvent();
  testAssociation();
  testNewCountry();
  testParseCountry();
  testVote();
  testTransaction();
  testAnswerPath();
  testHostRound();
  testApplyNoLock();
  testFormat();
  printf("reg11d_host: all checks passed\n");
  return 0;
}
