// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include "WifiSta.h"

namespace pianowifi {

// mac80211's WMI probe-response fallback uses five probes with 500 ms per reply.
constexpr uint32_t kConnIdleMs = 60000, kConnProbeWaitMs = 500, kConnProbeTries = 5;
constexpr uint32_t kConnArpBytes = 42, kConnApProbeBytes = 96;
constexpr uint32_t kConnMonitorDefault = 0;

// The low bit is the requested state. Preserve toggles even if the worker
// sleeps through an entire off/on cycle, so it always starts a fresh window.
inline uint32_t connMonitorControl(uint32_t previous, bool enabled)
{
  return (previous & 1u) == uint32_t(enabled) ? previous : previous + 1;
}

struct ConnProbeTarget {
  uint8_t source[4] = {}, gateway[4] = {};  // network byte order

  bool arp() const { return gateway[0] || gateway[1] || gateway[2] || gateway[3]; }
};

class WifiConnMonitor {
public:
  enum Outcome { kArpSent, kApSent, kDeferred, kLost };
  enum DataResult { kNoRecovery, kRecovered, kArpReply };
  struct Result { Outcome outcome; bool unanswered; };

  void setActive(bool active, uint64_t now)
  {
    if (active == active_) return;
    active_ = active;
    resetIdle(now);
  }

  void sync(uint32_t control, bool eligible, uint64_t now)
  {
    if (control != control_) {
      setActive(false, now);
      control_ = control;
    }
    setActive((control & 1u) && eligible, now);
  }

  bool active() const { return active_; }
  bool due(uint64_t now) const { return active_ && now >= deadline_; }
  bool probing() const { return active_ && (arpTarget_.arp() || apAttempts_ != 0); }
  bool starting() const { return !probing(); }

  bool receiveLiveness(uint64_t now)
  {
    if (!active_) return false;
    const bool recovered = probing();
    resetIdle(now);
    return recovered;
  }

  // Called by both validated DP receive paths. Ethernet SA can belong to a
  // bridged peer or the gateway, so use the MPDU transmitter for AP identity.
  DataResult receiveData(const Sta &s, const uint8_t *transmitter, uint16_t peerId,
                         const uint8_t *frame, uint32_t length, uint64_t now)
  {
    if (!active_) return kNoRecovery;
    const bool fromAp = transmitter ? stadetail::sameMac(transmitter, s.bssid) :
                        s.peerMapped && peerId != 0xffff && peerId == s.peerId;
    if (!fromAp) return kNoRecovery;
    const bool reply = frame && arpTarget_.arp() && length >= kConnArpBytes &&
                       matchesArpReply(frame, s.env.ownMac);
    const bool recovered = receiveLiveness(now);
    return reply ? kArpReply : recovered ? kRecovered : kNoRecovery;
  }

  bool receiveManagement(const WmiMgmtRx &rx, const Sta &s, uint64_t now)
  {
    if (!active_ || rx.bytes < kDot11HeaderBytes || (rx.status & kWmiRxStatusBad) ||
        (rx.frame[0] & 0x0f) ||
        (rx.freq ? rx.freq != s.choice.freq : rx.channel != s.choice.channel) ||
        (!(rx.frame[4] & 1) && !stadetail::sameMac(rx.frame + 4, s.env.ownMac)) ||
        !stadetail::sameMac(rx.frame + 10, s.bssid) || !stadetail::sameMac(rx.frame + 16, s.bssid)) return false;
    return receiveLiveness(now);
  }

  bool completeApProbe(uint32_t id, uint32_t status, uint64_t now)
  {
    if (!active_ || !id || id != apId_) return false;
    const bool directed = apAttempts_ <= kConnProbeTries - 3;
    if (directed && status == kWmiMgmtTxStatusOk) return receiveLiveness(now);
    apCompleted_ = directed || status == kWmiMgmtTxStatusOk;
    return false;
  }

  // ARP is diagnostic. Loss requires a full quiet window and unanswered
  // WMI probes, including three broadcast probes confirmed sent by firmware.
  // Missing TX completions or a failed broadcast submission defer the cycle.
  template <class SendArp, class SendAp>
  Result turn(uint64_t now, const ConnProbeTarget &target, SendArp sendArp, SendAp sendAp)
  {
    if (starting() && target.arp() && sendArp(target)) {
      arpTarget_ = target;
      deadline_ = now + kConnProbeWaitMs;
      return {kArpSent, false};
    }
    const bool unanswered = apId_ ? apCompleted_ : arpTarget_.arp();
    if (apId_ && !apCompleted_) {
      resetIdle(now);
      return {kDeferred, unanswered};
    }
    if (apAttempts_ == kConnProbeTries) {
      setActive(false, now);
      return {kLost, unanswered};
    }
    const uint32_t id = sendAp(apAttempts_ >= kConnProbeTries - 3);
    if (!id) {
      resetIdle(now);
      return {kDeferred, unanswered};
    }
    apId_ = id;
    apCompleted_ = false;
    ++apAttempts_;
    deadline_ = now + kConnProbeWaitMs;
    return {kApSent, unanswered};
  }

private:
  bool matchesArpReply(const uint8_t *frame, const uint8_t *own) const
  {
    constexpr uint8_t header[] = {0x08, 0x06, 0, 1, 0x08, 0, 6, 4, 0, 2};
    for (unsigned i = 0; i < sizeof header; ++i)
      if (frame[12 + i] != header[i]) return false;
    if (!stadetail::sameMac(frame + 32, own)) return false;
    for (unsigned i = 0; i < 4; ++i)
      if (frame[28 + i] != arpTarget_.gateway[i] || frame[38 + i] != arpTarget_.source[i]) return false;
    return true;
  }

  void resetIdle(uint64_t now)
  {
    arpTarget_ = {};
    apId_ = apAttempts_ = 0;
    apCompleted_ = false;
    deadline_ = now + kConnIdleMs;
  }

  bool active_ = false, apCompleted_ = false;
  uint32_t control_ = kConnMonitorDefault, apId_ = 0, apAttempts_ = 0;
  uint64_t deadline_ = 0;
  ConnProbeTarget arpTarget_;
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
