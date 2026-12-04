// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include "WifiSta.h"

namespace pianowifi {

// Ubuntu net/mac80211/mlme.c: 30 s of inactivity, then five probes with
// 500 ms per reply for the path without reliable null-data ACKs.
constexpr uint32_t kConnIdleMs = 30000, kConnProbeWaitMs = 500, kConnProbeTries = 5;
constexpr uint32_t kConnArpBytes = 42, kConnApProbeBytes = 96;

struct ConnProbeTarget {
  uint8_t source[4] = {}, gateway[4] = {};  // network byte order

  bool arp() const { return gateway[0] || gateway[1] || gateway[2] || gateway[3]; }
  bool operator==(const ConnProbeTarget &other) const
  {
    for (unsigned i = 0; i < 4; ++i)
      if (source[i] != other.source[i] || gateway[i] != other.gateway[i]) return false;
    return true;
  }
};

class WifiConnMonitor {
public:
  enum Outcome { kSent, kDeferred, kLost };
  struct Result { Outcome outcome; bool unanswered; };

  void setActive(bool active, uint64_t now)
  {
    if (active == active_) return;
    active_ = active;
    resetIdle(now);
  }

  bool due(uint64_t now) const { return active_ && now >= deadline_; }
  bool probing() const { return active_ && attempts_ != 0; }

  // Only an MSDU for our station proves data RX. AP ACKs, beacons, and
  // continued broadcast traffic can all survive a dead unicast RX path.
  bool receiveData(const uint8_t *frame, uint32_t length, const uint8_t *own, uint64_t now)
  {
    if (!active_ || length < 14 || (frame[0] & 1) || !stadetail::sameMac(frame, own)) return false;
    const bool recovered = probing();
    resetIdle(now);
    return recovered;
  }

  bool receiveProbeResponse(const WmiMgmtRx &rx, const Sta &s, uint64_t now)
  {
    if (!probing() || target_.arp() || rx.bytes < kDot11HeaderBytes + 12 || (rx.status & kWmiRxStatusBad) ||
        rx.frame[0] != kDot11SubtypeProbeResponse ||
        (rx.freq ? rx.freq != s.choice.freq : rx.channel != s.choice.channel) ||
        !stadetail::sameMac(rx.frame + 4, s.env.ownMac) || !stadetail::sameMac(rx.frame + 10, s.bssid) ||
        !stadetail::sameMac(rx.frame + 16, s.bssid)) return false;
    resetIdle(now);
    return true;
  }

  // Called at a due turn, after draining RX. An unsent probe is a local
  // deferral. A route change invalidates all attempts for the old target.
  template <class Send>
  Result turn(uint64_t now, const ConnProbeTarget &target, Send send)
  {
    if (attempts_ && !(target == target_)) {
      resetIdle(now);
      return {kDeferred, false};
    }
    const bool unanswered = attempts_ != 0;
    if (attempts_ == kConnProbeTries) {
      setActive(false, now);
      return {kLost, true};
    }
    // Like mac80211, use broadcast for the last three AP probe requests.
    if (!send(target, attempts_ >= kConnProbeTries - 3)) {
      attempts_ = 0;
      deadline_ = now + kConnProbeWaitMs;
      return {kDeferred, unanswered};
    }
    target_ = target;
    ++attempts_;
    deadline_ = now + kConnProbeWaitMs;
    return {kSent, unanswered};
  }

private:
  void resetIdle(uint64_t now)
  {
    attempts_ = 0;
    deadline_ = now + kConnIdleMs;
  }

  bool active_ = false;
  uint32_t attempts_ = 0;
  uint64_t deadline_ = 0;
  ConnProbeTarget target_;
};

inline void connBuildArp(uint8_t (&frame)[kConnArpBytes], const uint8_t *own, const ConnProbeTarget &target)
{
  // Ethernet II, ARP request for the gateway using this interface's IPv4
  // address. The normal receive path delivers the reply to macOS too.
  const uint8_t header[] = {0x08, 0x06, 0, 1, 0x08, 0, 6, 4, 0, 1};
  for (unsigned i = 0; i < 6; ++i) {
    frame[i] = 0xff;
    frame[6 + i] = frame[22 + i] = own[i];
    frame[32 + i] = 0;
  }
  for (unsigned i = 0; i < sizeof header; ++i) frame[12 + i] = header[i];
  for (unsigned i = 0; i < 4; ++i) {
    frame[28 + i] = target.source[i];
    frame[38 + i] = target.gateway[i];
  }
}

inline uint32_t connBuildApProbe(uint8_t *frame, const Sta &sta, bool broadcast, uint16_t seq)
{
  if (sta.ssidLength > kSsidMax) return 0;
  constexpr uint8_t all[] = {0xff, 0xff, 0xff, 0xff, 0xff, 0xff};
  const uint8_t *dest = broadcast ? all : sta.bssid;
  dot11detail::header(frame, kDot11SubtypeProbeRequest, dest, sta.env.ownMac, dest, seq);
  uint32_t at = kDot11HeaderBytes;
  frame[at++] = kDot11ElementSsid;
  frame[at++] = uint8_t(sta.ssidLength);
  for (unsigned i = 0; i < sta.ssidLength; ++i) frame[at++] = sta.ssid[i];
  uint8_t rates[12];
  const uint32_t count = dot11OfferRates(sta.choice.net, sta.choice.band5, rates, sizeof rates);
  const uint32_t basic = count < 8 ? count : 8;
  frame[at++] = kDot11ElementRates;
  frame[at++] = uint8_t(basic);
  for (unsigned i = 0; i < basic; ++i) frame[at++] = rates[i];
  if (count > basic) {
    frame[at++] = kDot11ElementExtRates;
    frame[at++] = uint8_t(count - basic);
    for (unsigned i = basic; i < count; ++i) frame[at++] = rates[i];
  }
  static_assert(kDot11HeaderBytes + 2 + kSsidMax + 4 + sizeof rates <= kConnApProbeBytes);
  return at;
}

}  // namespace pianowifi
