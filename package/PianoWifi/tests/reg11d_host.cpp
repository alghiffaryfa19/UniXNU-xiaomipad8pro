// SPDX-License-Identifier: BSD-2-Clause-Patent
// Build: c++ -std=c++20 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -I.. reg11d_host.cpp -o /tmp/reg11d_host && /tmp/reg11d_host
// PianoWifiReg11dV1 (2026-11-30, 20261130-wifi-h06/ANALYSIS.md section 5.6): the 802.11d country offload behind
// piano-wifi-reg-11d. The builders and the parser are checked against their bytes, the decision sequence against the
// shape of the behaviour (the scan follows the association, one country change per association, no unknown code, no
// repeat of the carried one), and the apply against the SET51 transaction it rides (WifiReg11d.h, WifiRegulatory.h): the
// code is queued, WMI_SET_CURRENT_COUNTRY goes out once, the firmware's regulatory event applies it into the snapshot the
// GET51 path reads, and until then nothing is acknowledged. No network identity anywhere.
#include "WifiReg11d.h"
#include <cassert>
#include <cstdio>
#include <cstring>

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
  assert(!p.scan && !p.station && !p.once && !p.watching && p.code == 0);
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
  testTransaction();
  testAnswerPath();
  testFormat();
  printf("reg11d_host: all checks passed\n");
  return 0;
}
