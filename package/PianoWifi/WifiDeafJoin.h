// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
#pragma once
#include <stddef.h>
#include <stdint.h>

// PianoWifiDeafJoinV1 (2026-11-30, 20261130-wifi-h06/ANALYSIS.md).
//
// After a beacon miss that the firmware reports, the following associations on the same firmware instance can be deaf: the
// access point answers the authentication and the association (management frames come through WMI), but the data path
// delivers nothing (no EAPOL message 1, no broadcast) and the firmware reports the next beacon miss 6-8 s after the station
// came up, join after join. Seven of eight boots with a natural beacon miss between 11-18 and 11-25 entered that loop, up to
// 16 joins long; Wi-Fi OFF/ON (a firmware restart) is what the owner used to end it. These helpers decide when the radio
// worker ends such a pass so that the ladder restarts the firmware (the same restart a dead firmware gets), and keep a short
// history of how associations ended, readable with machdep.piano_wifi_ends on the installed system (its console is the only
// other record and it overwrites).
//
// Modes (piano-wifi-deaf-restart=N, machdep.piano_wifi_deaf_restart, default 1 — the installed value compiled in;
// =0 = no change of behaviour):
//   1  a join that associated, was not authorized and received no data-path entry in the kDeafMinUpMs or more before it
//      ended (not by the user, a suspend or a drop test's own leave) restarts the firmware;
//   2  as 1, and every association that a beacon miss ended restarts the firmware right away (no deaf join first).
// A restart of this kind is taken at most once per kDeafRestartMinGapMs, so an access point that associates and stays silent
// cannot drive the restart back-off into its cap; within the gap the old behaviour (wait for the next SET20) applies.

namespace pianowifi {

constexpr uint32_t kDeafModeOff = 0, kDeafModeHeardNothing = 1, kDeafModeAfterBeaconMiss = 2, kDeafModeMax = 2;
constexpr uint64_t kDeafRestartMinGapMs = 120000;
// An association that ended sooner than this is not called deaf (a SET20 replaced right after the answer); message 1 of the
// four-way handshake comes about 130 ms after the association on the saved consoles, and access points repeat it after 1 s.
constexpr uint32_t kDeafMinUpMs = 2500;

enum DeafVerdict : uint32_t {
  kDeafNone = 0,          // nothing to do: the old behaviour
  kDeafHeardNothing = 1,  // the association heard nothing: restart
  kDeafBeaconMiss = 2,    // mode 2: a beacon miss ended the association: restart
  kDeafRateLimited = 3,   // a restart was wanted, but the last one is less than kDeafRestartMinGapMs ago
};

inline const char *deafVerdictName(uint32_t v)
{
  switch (v) {
  case kDeafNone: return "none";
  case kDeafHeardNothing: return "heard nothing";
  case kDeafBeaconMiss: return "beacon miss";
  case kDeafRateLimited: return "rate limited";
  default: return "?";
  }
}

struct DeafJoinInput {
  uint32_t mode = kDeafModeOff;
  bool associated = false;   // the association answer came (the data path was live for this join)
  bool authorized = false;   // the port opened
  uint32_t rxDuring = 0;     // data-path receive entries between the association and the end
  uint32_t upMs = 0;         // from the association to the end
  bool beaconMiss = false;   // the firmware's beacon miss ended it
  bool notOurs = false;      // not a user stop/leave, not the drop test's own leave
  bool stopRequested = false;// a suspend, a shutdown or the level's deadline took it down
  uint64_t nowMs = 0;
  uint64_t lastRestartMs = 0;// 0: none yet
};

inline uint32_t deafJoinVerdict(const DeafJoinInput &in)
{
  if (in.mode == kDeafModeOff || in.mode > kDeafModeMax || !in.notOurs || in.stopRequested || !in.associated) return kDeafNone;
  uint32_t want = kDeafNone;
  if (!in.authorized && in.rxDuring == 0 && in.upMs >= kDeafMinUpMs) want = kDeafHeardNothing;
  else if (in.mode >= kDeafModeAfterBeaconMiss && in.beaconMiss) want = kDeafBeaconMiss;
  if (want == kDeafNone) return kDeafNone;
  if (in.lastRestartMs && in.nowMs >= in.lastRestartMs && in.nowMs - in.lastRestartMs < kDeafRestartMinGapMs)
    return kDeafRateLimited;
  return want;
}

// How the associations of this boot ended: counts by kind and the last kEndRecords ends. Written by the radio worker only;
// a reader takes a copy (a torn record costs one line of a diagnostic, nothing else). No network identity is kept: the band
// and the channel, never a name or an address.
constexpr unsigned kEndKinds = 8, kEndRecords = 8;
enum EndKind : uint8_t {
  kEndOurs = 0,       // our leave, a stop, a suspend, the SET20 deadline, a replaced request
  kEndDeauth = 1,     // the access point's deauthentication
  kEndDisassoc = 2,   // the access point's disassociation
  kEndKickout = 3,    // the firmware's inactivity kickout, or other kickouts with piano-wifi-kickout-ends=1
  kEndBeaconMiss = 4, // the firmware's beacon miss (or the drop test's kind 2)
  kEndNoAnswer = 5,   // the join never associated (no answer, refused, failed)
  kEndVdevStopped = 6,
  kEndProbeTimeout = 7,
};

inline const char *endKindName(uint32_t k)
{
  switch (k) {
  case kEndOurs: return "ours";
  case kEndDeauth: return "deauth";
  case kEndDisassoc: return "disassoc";
  case kEndKickout: return "kickout";
  case kEndBeaconMiss: return "bmiss";
  case kEndNoAnswer: return "noassoc";
  case kEndVdevStopped: return "vdev-stop";
  case kEndProbeTimeout: return "probe-timeout";
  default: return "?";
  }
}

struct EndRecord {
  uint32_t atS = 0;        // seconds since the boot (the worker's clock)
  uint32_t upMs = 0;       // how long the station was up (0: never)
  uint32_t rx = 0;         // data-path entries received during it
  uint16_t reason = 0;     // IEEE or firmware reason
  uint8_t kind = 0;        // EndKind
  uint8_t verdict = 0;     // DeafVerdict taken
  uint8_t channel = 0;
  uint8_t authorized = 0;
  uint16_t generation = 0; // the SET20 generation (low bits)
};

struct EndHistory {
  EndRecord rec[kEndRecords];
  uint32_t next = 0, total = 0;
  uint32_t byKind[kEndKinds] = {};
  uint32_t deafJoins = 0, restarts = 0, rateLimited = 0, kickoutsKept = 0, lastKickoutReason = 0;

  void add(const EndRecord &r)
  {
    rec[next % kEndRecords] = r;
    next = (next + 1) % kEndRecords;
    ++total;
    if (r.kind < kEndKinds) ++byKind[r.kind];
    if (r.upMs >= kDeafMinUpMs && !r.authorized && r.rx == 0) ++deafJoins;
    if (r.verdict == kDeafHeardNothing || r.verdict == kDeafBeaconMiss) ++restarts;
    if (r.verdict == kDeafRateLimited) ++rateLimited;
  }

  // One line of counts, then the kept records oldest first. Returns the length written (without the NUL), never more than
  // capacity - 1; capacity 0 writes nothing.
  size_t format(char *out, size_t capacity, uint32_t mode) const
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
    put("PianoWifiEndsV1 mode ");
    num(mode);
    put(" ends ");
    num(total);
    for (unsigned k = 0; k < kEndKinds; ++k) {
      put(" ");
      put(endKindName(k));
      put(" ");
      num(byKind[k]);
    }
    put(" deaf ");
    num(deafJoins);
    put(" restarts ");
    num(restarts);
    put(" limited ");
    num(rateLimited);
    put(" kickouts-kept ");
    num(kickoutsKept);
    put(" last-kickout-reason ");
    num(lastKickoutReason);
    const uint32_t kept = total < kEndRecords ? total : kEndRecords;
    for (uint32_t i = 0; i < kept; ++i) {
      const EndRecord &r = rec[(next + kEndRecords - kept + i) % kEndRecords];
      put("; t ");
      num(r.atS);
      put(" ");
      put(endKindName(r.kind));
      put(" reason ");
      num(r.reason);
      put(" up ");
      num(r.upMs);
      put(" rx ");
      num(r.rx);
      put(" ch ");
      num(r.channel);
      put(r.authorized ? " auth" : " noauth");
      put(" gen ");
      num(r.generation);
      if (r.verdict) {
        put(" ");
        put(deafVerdictName(r.verdict));
      }
    }
    return at;
  }
};

}  // namespace pianowifi
