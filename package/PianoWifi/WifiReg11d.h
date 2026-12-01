// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
#pragma once
#include <stddef.h>
#include <stdint.h>
#include "WifiHw.h"
#include "WifiRegulatory.h"
#include "WifiWmi.h"

// PianoWifiReg11dV1 (2026-11-30, 20261130-wifi-h06/ANALYSIS.md section 5.6).
//
// Nothing on our side follows the APs' country: airportd sends no SET51, we run no 11d, and the firmware keeps its
// board-default regdb (CN on this board, which excludes the 5 GHz 100-144 channels). This is 802.11d country offload, the
// behaviour Linux's ath12k shows for the same firmware: when the station's virtual device is up, the firmware's 11d scan is
// started once (WMI_11D_SCAN_START; the firmware sweeps the bands itself on the period given and reads the country element
// of the beacons it hears), the firmware's WMI_11D_NEW_COUNTRY event is taken, and its alpha-2 code is applied through the
// SAME transaction an opt-in SET51 country change uses: WMI_SET_CURRENT_COUNTRY, answered by the firmware's
// WMI_REG_CHAN_LIST_CC event, which rebuilds the regdb and the channel list the driver already publishes — the country
// then reaches airportd through the existing GET51 / country reporting. Nothing here invents a country of its own.
//
// Modes (piano-wifi-reg-11d=N, default 2 — the installed value compiled in; 0 = today's behaviour exactly:
// no WMI 11d command, no event read):
//   1  the 11d scan follows the association (one start when it comes up, one stop at its end), at most one country change
//      per association, and only codes the SET51 machinery exists for (piano-wifi-reg-set=1) and ISO 3166-1 alpha-2
//      allows; the code the snapshot already carries is not applied again. What the firmware does not apply is never
//      acknowledged: "applied" is said only of a code the REG_CHAN_LIST_CC answer confirmed, and until then the previous
//      country (the board default, CN) stands as the fallback.
//   2  (2026-11-30, REG11D-HOST.md) the host reads the country itself: the access points' beacons and probe answers in
//      the scan results the driver already gathers carry the 802.11d Country element, and the host votes over the
//      distinct BSSIDs of the list — a code needs a majority of the distinct BSSIDs that vote and at least two of them
//      (one mis-set access point alone never moves the board); XX/ZZ and non-ISO codes are dropped before the vote
//      counts them. The voted code rides the SAME SET51 transaction mode 1 uses (requestCountry, one
//      WMI_SET_CURRENT_COUNTRY, the REG_CHAN_LIST_CC answer rebuilds the regdb and the channel list); the carried
//      country (the board default, CN) stands until the answer confirms the change. One change per scan round (the
//      round's completion returns it; passBegin too); the firmware's 11d service bit and its scan and event play no part.
//
// Host tests: tests/reg11d_host.cpp (the builders and parser against their bytes, the decisions against the sequence).

namespace pianowifi {

constexpr uint32_t kReg11dModeOff = 0, kReg11dModeOn = 1, kReg11dModeHost = 2, kReg11dModeMax = 2;
// The scan period the firmware's own host gives (600 s): the firmware repeats its sweep on it for as long as the scan runs.
constexpr uint32_t kReg11dScanPeriodMs = 600000;

// A service bit of the service-ready event's bitmap (an array of four words; the bit numbered over the whole array).
inline bool wmiServiceSeen(const uint32_t *bitmap, uint32_t service)
{
  return bitmap && service < 128 && (bitmap[service / 32] >> (service % 32) & 1u) != 0;
}

// WMI_11D_SCAN_START: one structure of three words (the virtual device, the scan period, the start interval), no TLV
// behind it — the layout the firmware's own host writes.
inline uint32_t wmiBuild11dScanStart(WmiWriter &w, uint8_t *buffer, uint32_t capacity, uint32_t vdevId,
                                     uint32_t scanPeriodMs)
{
  wmiBegin(w, buffer, capacity, kWmiCmd11dScanStart);
  uint8_t *cmd = wmiStruct(w, kWmiTag11dScanStartCmd, 3);
  if (cmd) {
    wmiPut(cmd, 0, vdevId);
    wmiPut(cmd, 1, scanPeriodMs);
    wmiPut(cmd, 2, 0);   // the first sweep begins at once
  }
  return wmiEnd(w);
}

// WMI_11D_SCAN_STOP: one structure of one word (the virtual device).
inline uint32_t wmiBuild11dScanStop(WmiWriter &w, uint8_t *buffer, uint32_t capacity, uint32_t vdevId)
{
  wmiBegin(w, buffer, capacity, kWmiCmd11dScanStop);
  uint8_t *cmd = wmiStruct(w, kWmiTag11dScanStopCmd, 1);
  if (cmd) wmiPut(cmd, 0, vdevId);
  return wmiEnd(w);
}

// WMI_11D_NEW_COUNTRY: its fixed structure is one word, the code's two characters in the low half (the same layout as the
// regulatory event's country word, which the SET51 path already reads).
inline bool wmiParse11dNewCountry(uint16_t &country, const uint8_t *payload, uint32_t length)
{
  uint32_t size = 0;
  const uint8_t *ev = wmiFind(payload, length, kWmiTag11dNewCountryEvent, &size);
  if (!ev || size < 4) return false;
  country = uint16_t(wmiGet(ev, 0));
  return true;
}

// What a decision was refused for, one word for the log and a counter each for the sysctl.
enum Reg11dRefusal : uint32_t {
  kReg11dOk = 0,        // queued for the SET51 transaction (its own receipt decides Applied or not)
  kReg11dOff,           // mode 0: nothing of 11d runs
  kReg11dNoService,     // the firmware's service bitmap has no 11d-offload bit
  kReg11dInvalid,       // not an ISO 3166-1 alpha-2 code: never applied, the fallback stands
  kReg11dSame,          // the code the regulatory snapshot already carries
  kReg11dOnce,          // one country change per association (mode 1) or scan round (mode 2): the second waits
  kReg11dNoRegSet,      // piano-wifi-reg-set is off: the SET51 transaction does not exist to carry the code
  kReg11dBusy,          // the transaction queue did not take the code (a country is outstanding or ambiguous)
  kReg11dFailed,        // the transaction ended in anything but Applied (rejected, transport, timeout, cancelled)
};

inline const char *reg11dRefusalName(uint32_t r)
{
  switch (r) {
  case kReg11dOk: return "ok";
  case kReg11dOff: return "off";
  case kReg11dNoService: return "no 11d service";
  case kReg11dInvalid: return "not an ISO alpha-2 code";
  case kReg11dSame: return "the country already carried";
  case kReg11dOnce: return "one country change per association or scan round";
  case kReg11dNoRegSet: return "piano-wifi-reg-set is off";
  case kReg11dBusy: return "the country transaction is busy";
  default: return "the country transaction did not apply it";
  }
}

enum Reg11dAction : uint32_t { kReg11dActNone = 0, kReg11dActStart = 1, kReg11dActStop = 2 };

// Mode 2's vote over a scan list (REG11D-HOST.md): the list keeps one entry per BSSID, so its entries are the distinct
// BSSIDs, and each counts once no matter how many frames or channels carried it. An entry with no Country element does
// not vote (and takes no place in the count); an XX/ZZ or otherwise non-ISO code is dropped before the count too. The
// decision needs at least two distinct BSSIDs agreeing and a majority of those that vote; a tie decides nothing (the
// carried country stands). Returns the code as countryAlpha2Word, 0 when no decision.
inline uint16_t reg11dVote(const ScanList &list)
{
  struct Ballot {
    uint16_t code;
    uint32_t votes;
  };
  Ballot ballot[kScanEntriesMax];
  uint32_t codes = 0, voters = 0;
  for (uint32_t i = 0; i < list.count; ++i) {
    const ScanEntry &e = list.entries[i];
    if (!e.countrySeen) continue;
    const uint16_t code = countryAlpha2Word(uint8_t(e.country[0]), uint8_t(e.country[1]));
    if (!isoCountryAlpha2(uint8_t(code), uint8_t(code >> 8))) continue;
    ++voters;
    uint32_t j = 0;
    while (j < codes && ballot[j].code != code) ++j;
    if (j == codes) {
      ballot[codes].code = code;
      ballot[codes].votes = 0;
      ++codes;
    }
    ++ballot[j].votes;
  }
  uint16_t top = 0;
  uint32_t topVotes = 0;
  bool tie = false;
  for (uint32_t j = 0; j < codes; ++j) {
    if (ballot[j].votes > topVotes) {
      top = ballot[j].code;
      topVotes = ballot[j].votes;
      tie = false;
    } else if (ballot[j].votes == topVotes) {
      tie = true;
    }
  }
  if (!topVotes || tie || topVotes < 2 || topVotes * 2 <= voters) return 0;
  return top;
}

struct Reg11d {
  uint32_t mode = kReg11dModeOff;
  bool service = false;        // the firmware advertised 11d offload (sticky: the service-ready event's bitmap)
  bool noService = false;      // the firmware's service-ready bitmap was seen WITHOUT the 11d-offload bit: the scan can
                               // never start this boot (sticky, logged once — no fallback, PianoWifiReg11dV1)
  bool scan = false;           // an 11d scan was started for the current association and not stopped
  bool station = false;        // the station was live on the last turn (the edge)
  bool once = false;           // a country change was attempted for this association (at most one)
  bool watching = false;       // a SET51 transaction is outstanding; the receipt decides it
  // Mode 2 (REG11D-HOST.md): a scan round of the background list ended with its vote still to run; the vote waits for a
  // transaction still out, so one round's completion never queues a second country on top of the one it carried.
  bool voteDue = false;
  uint32_t rounds = 0, votes = 0;   // mode 2: the scan rounds that ended, the votes that produced a code
  // The outstanding transaction's receipt, written by the publication under the owner's lock (the same pointer the
  // opt-in SET51 ioctl uses, held here so it outlives the turn that queued the code).
  CountrySetResult receipt = CountrySetResult::Cancelled;
  uint16_t code = 0;           // the code the outstanding transaction carries
  uint16_t last = 0;           // the last code the SET51 path applied (0: none), as countryAlpha2Word
  // This boot's counts (a pass's firmware restart resets the scan, never the counts).
  uint32_t ups = 0, downs = 0, starts = 0, stops = 0, events = 0, applied = 0, refused = 0;
  uint32_t invalid = 0, same = 0, onceCount = 0, noRegSet = 0, busy = 0, failed = 0;

  void passBegin()
  {
    // The firmware's scan state is gone with its instance; the new association starts its own.
    scan = station = once = watching = false;
    voteDue = false;
    receipt = CountrySetResult::Cancelled;
    code = 0;
  }

  // Mode 2: a round of the background scan list ended (PianoWifiScanRefreshV1's completion, either way it went). The
  // round's one change returns and its vote may run at the ladder's next turn — over the list as it then stands, on the
  // ladder's own thread (the only writer of the list and of this state).
  void roundComplete()
  {
    ++rounds;
    once = false;
    voteDue = true;
  }

  // The station's association went live or ended (ath12k starts the 11d scan with the vdev and stops it at the vdev's
  // stop): one start per association, one stop at its end. A start the transport lost is not repeated for the same
  // firmware instance, and a stop it lost is not repeated either — the period is 600 s and the vdev's stop ends it.
  Reg11dAction association(bool up)
  {
    Reg11dAction act = kReg11dActNone;
    if (up && !station) {
      ++ups;
      if (!scan && mode && service) {
        scan = true;
        ++starts;
        act = kReg11dActStart;
      }
    } else if (!up && station) {
      ++downs;
      once = false;
      if (scan) {
        scan = false;
        ++stops;
        act = kReg11dActStop;
      }
    }
    station = up;
    return act;
  }

  // The firmware's 11d new-country event: what may be handed to the SET51 transaction. `current` is the code the
  // regulatory snapshot carries (0: none is known yet — the first regulatory event has not been applied). The decision
  // never applies an unknown code, never repeats the carried one, and spends the association's one change only on a code
  // the SET51 machinery can carry.
  Reg11dRefusal newCountry(uint16_t country, uint16_t current, bool regSet)
  {
    ++events;
    const bool valid = isoCountryAlpha2(uint8_t(country), uint8_t(country >> 8));
    if (!valid) {
      ++invalid;
      ++refused;
      return kReg11dInvalid;
    }
    if (country == current) {
      ++same;
      ++refused;
      return kReg11dSame;
    }
    if (once) {
      ++onceCount;
      ++refused;
      return kReg11dOnce;
    }
    once = true;   // the association's one attempt is spent whether or not the transaction takes it
    if (!regSet) {
      ++noRegSet;
      ++refused;
      return kReg11dNoRegSet;
    }
    code = country;
    return kReg11dOk;
  }

  // The transaction was queued (the publication holds the receipt until it resolves) or refused at once.
  void queued()
  {
    watching = true;
    receipt = CountrySetResult::Pending;
  }

  void resolved(CountrySetResult r)
  {
    watching = false;
    if (r == CountrySetResult::Applied) {
      ++applied;
      last = code;
      return;
    }
    ++refused;
    ++failed;
  }

  // The outstanding transaction's turn (the publication's own expiry caps it at kCountrySetTimeoutMs). 0: still
  // outstanding (or nothing is); 1: the firmware applied the code this turn; 2: it did not (the caller says so).
  uint32_t watchTurn()
  {
    if (!watching || receipt == CountrySetResult::Pending) return 0;
    const bool ok = receipt == CountrySetResult::Applied;
    resolved(receipt);
    return ok ? 1u : 2u;
  }

  // One line for the sysctl: the mode, the service bit, the scans, the events, the codes, the refusals by kind, then the
  // last code the firmware applied (never a network identity, only the two letters of the country), and mode 2's scan
  // rounds and votes.
  size_t format(char *out, size_t capacity) const
  {
    if (!capacity) return 0;
    size_t at = 0;
    auto put = [&](const char *s) {
      while (*s && at + 1 < capacity) out[at++] = *s++;
      out[at] = 0;
    };
    auto num = [&](uint64_t v) {
      char b[24];
      unsigned n = 0;
      do {
        b[n++] = char('0' + v % 10);
        v /= 10;
      } while (v && n < sizeof b);
      while (n && at + 1 < capacity) out[at++] = b[--n];
      out[at] = 0;
    };
    auto alpha = [&](uint16_t c) {
      const char a[2] = {char(c & 0xffu), 0};
      put(a);
      const char b[2] = {char(c >> 8), 0};
      put(b);
    };
    put("PianoWifiReg11dV1 mode ");
    num(mode);
    put(" service ");
    num(service ? 1u : 0u);
    put(" no-service ");
    num(noService ? 1u : 0u);
    put(" up ");
    num(ups);
    put(" down ");
    num(downs);
    put(" scan-start ");
    num(starts);
    put(" scan-stop ");
    num(stops);
    put(" events ");
    num(events);
    put(" applied ");
    num(applied);
    put(" refused ");
    num(refused);
    put(" invalid ");
    num(invalid);
    put(" same ");
    num(same);
    put(" once ");
    num(onceCount);
    put(" reg-set-off ");
    num(noRegSet);
    put(" busy ");
    num(busy);
    put(" failed ");
    num(failed);
    put(" last ");
    if (last) alpha(last);
    else put("none");
    put(" rounds ");
    num(rounds);
    put(" votes ");
    num(votes);
    return at;
  }
};

}  // namespace pianowifi
