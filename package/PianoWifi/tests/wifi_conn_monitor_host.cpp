// SPDX-License-Identifier: BSD-2-Clause-Patent
// Build: c++ -std=c++20 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -I.. wifi_conn_monitor_host.cpp -o /tmp/wifi_conn_monitor_host && /tmp/wifi_conn_monitor_host
#include "wifi_station_model.h"
#include "WifiConnMonitor.h"

namespace {
using namespace wifi_test;

constexpr ConnProbeTarget kGateway{{192, 0, 2, 5}, {192, 0, 2, 1}};
constexpr uint8_t kBroadcast[] = {0xff, 0xff, 0xff, 0xff, 0xff, 0xff};

void join(Station &station, bool scanFirst = false)
{
  piano_wifi_profile profile{};
  std::memcpy(profile.ssid, kSsid, sizeof kSsid);
  profile.ssid_len = sizeof kSsid;
  profile.security = PianoWifiSecWpa2Psk;
  station.hearBeacon();
  station.begin(profile, scanFirst);
  if (scanFirst) {
    for (unsigned i = 0; i < 10 && !station.pendingScan; ++i) station.turn();
    station.finishScan(true);
  }
  station.joined();
  station.sta.authorized = true;
}

bool firmwareEvent(Station &station, uint32_t id, uint32_t tag, std::initializer_list<uint32_t> words,
                   const uint8_t *mac = nullptr)
{
  uint8_t bytes[64];
  WmiWriter writer;
  wmiBegin(writer, bytes, sizeof bytes, id);
  auto *fixed = wmiStruct(writer, tag, uint32_t(words.size()));
  CHECK(fixed);
  unsigned index = 0;
  for (uint32_t word : words) wmiPut(fixed, index++, word);
  if (mac) {
    CHECK(words.size() >= 2);
    std::memcpy(fixed, mac, 6);
  }
  return staOnEvent(station.sta, id, bytes + kWmiCmdHeaderBytes, wmiEnd(writer) - kWmiCmdHeaderBytes, station.now);
}

struct LinkNotices {
  struct piano_wifi_assoc_snapshot snapshot{};
  apple::Association last;

  apple::AssociationEvents observe(const Sta &sta, bool userStop = false)
  {
    staSnapshotLink(sta, snapshot);
    snapshot.associate_result = staAppleAssociateResult(sta);
    snapshot.user_stop = userStop;
    const auto next = apple::associationFromSnapshot(snapshot);
    const auto events = apple::associationEvents(last, next, userStop);
    last = next;
    return events;
  }

  void checkDown(const Sta &sta, uint16_t reason)
  {
    const auto events = observe(sta);
    CHECK(events.count == 3 && events.codes[0] == apple::kEvLinkChanged && events.codes[1] == apple::kEvSsidChanged &&
          events.codes[2] == apple::kEvBssidChanged);
    CHECK(!last.associated && !last.authorized);
    CHECK(std::all_of(last.bssid, last.bssid + sizeof last.bssid, [](uint8_t b) { return b == 0; }));
    CHECK(std::memcmp(sta.bssid, kApMac, sizeof kApMac) == 0); // firmware peer deletion still has its address

    const auto link = apple::associationLinkEvent(last, snapshot);
    const auto payload = apple::bsdEventPayload(events.codes[0], link, false);
    CHECK(payload.size == 32 && static_cast<const uint8_t *>(payload.data)[0] == 1);
    CHECK(static_cast<const uint8_t *>(payload.data)[0x10] == 1);
    CHECK(wmiGet(static_cast<const uint8_t *>(payload.data), 5) == reason);
    CHECK(!observe(sta).count);
  }
};

void testBeaconMiss()
{
  Station station;
  LinkNotices notices;
  join(station);
  CHECK(notices.observe(station.sta).count == 4 && notices.last.authorized);
  CHECK(!firmwareEvent(station, kWmiEvtRoam, kWmiTagRoamEvent, {1, kWmiRoamReasonBeaconMiss, 0}));
  CHECK(firmwareEvent(station, kWmiEvtRoam, kWmiTagRoamEvent, {0, 3, 0})); // low RSSI
  CHECK(staLinkLive(station.sta) && !notices.observe(station.sta).count);
  CHECK(firmwareEvent(station, kWmiEvtRoam, kWmiTagRoamEvent, {0, 0x20 | kWmiRoamReasonBeaconMiss, 0}));
  CHECK(station.sta.disconnect == kStaDiscBeaconMiss && station.sta.step == kStaTeardown);
  notices.checkDown(station.sta, kDot11ReasonInactivity);
  CHECK(firmwareEvent(station, kWmiEvtRoam, kWmiTagRoamEvent, {0, kWmiRoamReasonBeaconMiss, 0}));
  CHECK(!notices.observe(station.sta).count);
  station.runTo(kStaDone);
  station.checkTeardown();
  join(station, true);
  CHECK(notices.observe(station.sta).count == 4 && notices.last.authorized);
}

void testKickout()
{
  Station station;
  LinkNotices notices;
  join(station);
  notices.observe(station.sta);
  CHECK(!firmwareEvent(station, kWmiEvtPeerStaKickout, kWmiTagPeerStaKickoutEvent,
                        {0, 0, kWmiKickoutReasonInactivity, 0}, kStaMac));
  CHECK(firmwareEvent(station, kWmiEvtPeerStaKickout, kWmiTagPeerStaKickoutEvent, {0, 0, 1, 0}, kApMac));
  CHECK(station.sta.kickouts == 1 && !station.sta.disconnect && !notices.observe(station.sta).count);
  CHECK(firmwareEvent(station, kWmiEvtPeerStaKickout, kWmiTagPeerStaKickoutEvent,
                       {0, 0, kWmiKickoutReasonInactivity, 0}, kApMac));
  CHECK(station.sta.disconnect == kStaDiscKickout);
  notices.checkDown(station.sta, kDot11ReasonInactivity);
  station.runTo(kStaDone);
  station.checkTeardown();
}

void testVdevStop()
{
  Station station;
  LinkNotices notices;
  join(station);
  notices.observe(station.sta);
  CHECK(!firmwareEvent(station, kWmiEvtVdevStopped, kWmiTagVdevStoppedEvent, {1}));
  CHECK(!firmwareEvent(station, kWmiEvtVdevStopped, kWmiTagVdevStoppedEvent, {}));
  CHECK(staLinkLive(station.sta) && !notices.observe(station.sta).count);
  station.event(kWmiEvtVdevStopped, kWmiTagVdevStoppedEvent, {0});
  CHECK(station.sta.disconnect == kStaDiscVdevStopped);
  notices.checkDown(station.sta, kDot11ReasonUnspecified);
  station.runTo(kStaDone);
  CHECK(station.sta.peerDeleted && station.sta.vdevStopped && !station.sta.teardownIncomplete);
  CHECK(!station.sta.downSent && !station.sta.stopSent);

  join(station);
  notices.observe(station.sta);
  staStop(station.sta, station.now);
  notices.observe(station.sta, true);
  const auto link = apple::associationLinkEvent(notices.last, notices.snapshot);
  CHECK(link.down && !link.involuntary && !link.reason);
  station.runTo(kStaStopped);
  station.checkTeardown();
  CHECK(!station.sta.disconnect);

  join(station);
  notices.observe(station.sta);
  station.event(kWmiEvtRoam, kWmiTagRoamEvent, {0, kWmiRoamReasonBeaconMiss, 0});
  station.event(kWmiEvtVdevStopped, kWmiTagVdevStoppedEvent, {0});
  CHECK(station.sta.disconnect == kStaDiscBeaconMiss);
  notices.checkDown(station.sta, kDot11ReasonInactivity);
  station.runTo(kStaDone);
  CHECK(station.sta.peerDeleted && station.sta.vdevStopped && !station.sta.stopSent && !station.sta.teardownIncomplete);
}

bool receiveEthernet(ReceiveRings &rings, WifiConnMonitor &monitor, const uint8_t *dest, uint64_t now)
{
  const uint32_t cookie = rings.takeBuffer();
  rings.postReceive(cookie, 0);
  std::memcpy(rings.rx.refillVa[cookie] + kRxDescBytes, dest, 6);
  bool recovered = false;
  CHECK(dpPoll(rings.dp, rings.io, [&](uint32_t kind, const uint8_t *frame, uint32_t length) {
    CHECK(kind == kDpRxEthernet);
    recovered = monitor.receiveData(frame, length, kStaMac, now);
  }) == 1);
  return recovered;
}

void testSilentRxDeath()
{
  Station station;
  LinkNotices notices;
  ReceiveRings rings;
  WifiConnMonitor monitor;
  join(station);
  notices.observe(station.sta);
  dpTxSetupPeer(rings.dp, rings.io, 0, kDpPdevSingle, nullptr);
  monitor.setActive(true, station.now);
  const uint64_t idle = station.now + kConnIdleMs;
  const auto send = [&](const ConnProbeTarget &target, bool) {
    uint8_t frame[kConnArpBytes];
    connBuildArp(frame, kStaMac, target);
    constexpr uint8_t expected[] = {
        0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 2, 0, 0, 0, 0, 1, 8, 6, 0, 1, 8, 0, 6, 4, 0, 1,
        2, 0, 0, 0, 0, 1, 192, 0, 2, 5, 0, 0, 0, 0, 0, 0, 192, 0, 2, 1,
    };
    static_assert(sizeof expected == sizeof frame);
    CHECK(std::memcmp(frame, expected, sizeof frame) == 0);
    return dpSend(rings.dp, rings.io, frame, sizeof frame);
  };
  CHECK(!monitor.due(idle - 1));
  station.now = idle;
  for (unsigned i = 0; i < kConnProbeTries; ++i) {
    station.hearBeacon();
    CHECK(!receiveEthernet(rings, monitor, kBroadcast, station.now));
    CHECK(monitor.due(station.now));
    const auto result = monitor.turn(station.now, kGateway, send);
    CHECK(result.outcome == WifiConnMonitor::kSent && result.unanswered == (i != 0));
    CHECK(staLinkLive(station.sta) && !notices.observe(station.sta).count);
    CHECK(!monitor.due(station.now + kConnProbeWaitMs - 1));
    station.now += kConnProbeWaitMs;
  }
  CHECK(!receiveEthernet(rings, monitor, kBroadcast, station.now));
  CHECK(monitor.due(station.now));
  const auto result = monitor.turn(station.now, kGateway, send);
  CHECK(result.outcome == WifiConnMonitor::kLost && result.unanswered);
  CHECK(rings.dp.st.txFrames == kConnProbeTries && rings.dp.st.rxFrames == kConnProbeTries + 1);
  CHECK(staConnectionLost(station.sta, kStaDiscProbeTimeout, kDot11ReasonInactivity, station.now));
  notices.checkDown(station.sta, kDot11ReasonInactivity);
  station.runTo(kStaDone);
  station.checkTeardown();
  rings.checkAllBuffersPosted();
}

void testDataRecovery()
{
  ReceiveRings rings;
  WifiConnMonitor monitor;
  monitor.setActive(true, 0);
  CHECK(!receiveEthernet(rings, monitor, kStaMac, 1000));
  CHECK(!monitor.due(kConnIdleMs) && monitor.due(kConnIdleMs + 1000));
  const auto send = [](const ConnProbeTarget &, bool) { return true; };
  CHECK(monitor.turn(kConnIdleMs + 1000, kGateway, send).outcome == WifiConnMonitor::kSent);
  const uint64_t deadline = kConnIdleMs + 1000 + kConnProbeWaitMs;
  CHECK(!receiveEthernet(rings, monitor, kApMac, deadline));
  CHECK(monitor.due(deadline));
  CHECK(receiveEthernet(rings, monitor, kStaMac, deadline));
  CHECK(!monitor.probing() && !monitor.due(deadline));
  CHECK(monitor.due(deadline + kConnIdleMs));
}

void testApProbeFallback()
{
  Station station;
  WifiConnMonitor monitor;
  join(station);
  monitor.setActive(true, 0);
  unsigned sent = 0;
  const auto send = [&](const ConnProbeTarget &target, bool broadcast) {
    CHECK(!target.arp() && broadcast == (sent >= 2));
    uint8_t frame[kConnApProbeBytes];
    const uint32_t size = connBuildApProbe(frame, station.sta, broadcast, uint16_t(++sent));
    const uint8_t *dest = broadcast ? kBroadcast : kApMac;
    CHECK(size > kDot11HeaderBytes && frame[0] == 0x40);
    CHECK(std::memcmp(frame + 4, dest, 6) == 0 && std::memcmp(frame + 10, kStaMac, 6) == 0);
    CHECK(std::memcmp(frame + 16, dest, 6) == 0);
    CHECK(frame[24] == kDot11ElementSsid && frame[25] == sizeof kSsid && std::memcmp(frame + 26, kSsid, sizeof kSsid) == 0);
    return true;
  };
  for (unsigned i = 0; i < kConnProbeTries; ++i) {
    const uint64_t now = kConnIdleMs + i * kConnProbeWaitMs;
    CHECK(monitor.due(now) && monitor.turn(now, {}, send).outcome == WifiConnMonitor::kSent);
  }
  uint8_t response[kDot11HeaderBytes + 12]{};
  dot11detail::header(response, kDot11SubtypeProbeResponse, kStaMac, kApMac, kApMac, 1);
  WmiMgmtRx rx;
  rx.frame = response;
  rx.bytes = sizeof response;
  rx.freq = station.airFreq + 20;
  const uint64_t replyAt = kConnIdleMs + kConnProbeTries * kConnProbeWaitMs;
  CHECK(!monitor.receiveProbeResponse(rx, station.sta, replyAt));
  rx.freq = station.airFreq;
  response[4] |= 1;
  CHECK(!monitor.receiveProbeResponse(rx, station.sta, replyAt));
  response[4] &= uint8_t(~1);
  response[0] = kDot11SubtypeBeacon;
  CHECK(!monitor.receiveProbeResponse(rx, station.sta, replyAt));
  response[0] = kDot11SubtypeProbeResponse;
  CHECK(monitor.receiveProbeResponse(rx, station.sta, replyAt));
  CHECK(!monitor.probing() && !monitor.due(replyAt));
}

void testLocalDeferrals()
{
  WifiConnMonitor monitor;
  monitor.setActive(true, 0);
  const auto blocked = [](const ConnProbeTarget &, bool) { return false; };
  for (unsigned i = 0; i < 2 * kConnProbeTries; ++i) {
    const uint64_t now = kConnIdleMs + i * kConnProbeWaitMs;
    CHECK(monitor.due(now));
    const auto result = monitor.turn(now, kGateway, blocked);
    CHECK(result.outcome == WifiConnMonitor::kDeferred && !result.unanswered && !monitor.probing());
  }
  const auto send = [](const ConnProbeTarget &, bool) { return true; };
  const uint64_t first = kConnIdleMs + 2 * kConnProbeTries * kConnProbeWaitMs;
  CHECK(monitor.turn(first, kGateway, send).outcome == WifiConnMonitor::kSent);
  const uint64_t routeChanged = first + kConnProbeWaitMs;
  const auto noSend = [](const ConnProbeTarget &, bool) { CHECK(false); return false; };
  CHECK(monitor.turn(routeChanged, {}, noSend).outcome == WifiConnMonitor::kDeferred);
  CHECK(!monitor.probing() && !monitor.due(routeChanged + kConnIdleMs - 1));
  CHECK(monitor.due(routeChanged + kConnIdleMs));
  CHECK(monitor.turn(routeChanged + kConnIdleMs, {}, send).outcome == WifiConnMonitor::kSent);
  monitor.setActive(false, routeChanged + kConnIdleMs + 1);
  CHECK(!monitor.probing() && !monitor.due(routeChanged + 2 * kConnIdleMs));
  monitor.setActive(true, routeChanged + 2 * kConnIdleMs);
  CHECK(!monitor.due(routeChanged + 3 * kConnIdleMs - 1));
}
}  // namespace

int main()
{
  testBeaconMiss();
  testKickout();
  testVdevStop();
  testSilentRxDeath();
  testDataRecovery();
  testApProbeFallback();
  testLocalDeferrals();
  std::puts("wifi_conn_monitor_host: all 7 scenarios passed");
}
