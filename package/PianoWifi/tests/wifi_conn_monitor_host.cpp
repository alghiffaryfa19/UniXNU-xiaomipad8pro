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

void testFirmwareHints()
{
  Station station;
  LinkNotices notices;
  join(station);
  station.sta.options.deferLossHints = true;
  notices.observe(station.sta);
  station.event(kWmiEvtRoam, kWmiTagRoamEvent, {0, kWmiRoamReasonBeaconMiss, 0});
  CHECK(firmwareEvent(station, kWmiEvtPeerStaKickout, kWmiTagPeerStaKickoutEvent,
                       {0, 0, kWmiKickoutReasonInactivity, 0}, kApMac));
  CHECK(station.sta.beaconMisses == 1 && station.sta.kickouts == 1);
  CHECK(staLinkLive(station.sta) && !notices.observe(station.sta).count);
  station.event(kWmiEvtVdevStopped, kWmiTagVdevStoppedEvent, {0});
  CHECK(station.sta.disconnect == kStaDiscVdevStopped);
  notices.checkDown(station.sta, kDot11ReasonUnspecified);
}

struct Probes {
  WifiConnMonitor monitor;
  ConnProbeTarget route = kGateway;
  unsigned arp = 0, ap = 0;
  bool arpAvailable = true, apAvailable = true, lastBroadcast = false;

  WifiConnMonitor::Result send(uint64_t now)
  {
    CHECK(monitor.due(now));
    return monitor.turn(now, route,
                        [&](const ConnProbeTarget &target) {
                          CHECK(target.arp());
                          if (!arpAvailable) return false;
                          ++arp;
                          return true;
                        },
                        [&](bool broadcast) -> uint32_t {
                          if (!apAvailable) return 0;
                          lastBroadcast = broadcast;
                          return ++ap;
                        });
  }

  void complete(uint64_t now)
  {
    CHECK(!monitor.completeApProbe(ap, lastBroadcast ? 0 : 1, now));
  }
};

enum RxRing { kNormal, kRelease };

WifiConnMonitor::DataResult receiveFrame(ReceiveRings &rings, WifiConnMonitor &monitor, const Sta &sta,
                                         const uint8_t *bytes, uint32_t length, uint64_t now, RxRing ring,
                                         const uint8_t *transmitter = kApMac, uint32_t errors = 0)
{
  const uint32_t cookie = rings.takeBuffer();
  uint8_t *buffer = rings.rx.refillVa[cookie];
  std::memset(buffer, 0, kRxBufferBytes);
  wmiPut(buffer + kRxDescInfo14, 0, kRxDescMsduDone);
  wmiPut(buffer + kRxDescInfo13, 0, errors);
  wmiPut(buffer + kRxDescInfo10, 0, length);
  wmiPut(buffer + kRxDescInfo11, 0, kRxDecapEthernet << kRxDescDecapShift);
  uint16_t info5 = kRxDescFirstMsdu | kRxDescLastMsdu;
  std::memcpy(buffer + kRxDescInfo5, &info5, sizeof info5);
  if (transmitter) {
    wmiPut(buffer + kRxDescMpduInfo4, 0, kRxDescAddr2Valid);
    std::memcpy(buffer + kRxDescAddr2, transmitter, 6);
  } else {
    const uint16_t peer = uint16_t(sta.peerId);
    std::memcpy(buffer + kRxDescPeerId, &peer, sizeof peer);
  }
  if (length) std::memcpy(buffer + kRxDescBytes, bytes, length);
  if (ring == kNormal) {
    rings.post(rings.dp.reo, rings.rx.refillBus[cookie], rings.rx.rbm, cookie, 0, kDpMsduFirst | kDpMsduLast);
  } else {
    CeRing &release = rings.dp.rel3;
    uint8_t *entry = release.va + 4 * *release.theirs;
    rings.post(release, rings.rx.refillBus[cookie], rings.rx.rbm, cookie, 0);
    wmiPut(entry, 2, kDpRelSrcReo | kDpReoErrQueueAddrZero << 26);
  }
  unsigned delivered = 0;
  WifiConnMonitor::DataResult result = WifiConnMonitor::kNoRecovery;
  CHECK(dpPoll(rings.dp, rings.io,
               [&](uint32_t kind, const uint8_t *frame, uint32_t size) {
                 CHECK(kind == kDpRxEthernet && size == length && !std::memcmp(frame, bytes, size));
                 ++delivered;
               },
               [&](const uint8_t *addr2, uint16_t peer, const uint8_t *frame, uint32_t size) {
                 result = monitor.receiveData(sta, addr2, peer, frame, size, now);
               }) == 1);
  CHECK(delivered == unsigned(length != 0 && !(errors & (kRxDescErrors | kRxDescNullData))));
  return result;
}

void testSilentRxDeath()
{
  Station station;
  LinkNotices notices;
  Probes probes;
  join(station);
  notices.observe(station.sta);
  probes.monitor.sync(1, true, station.now);
  const uint64_t idle = station.now + kConnIdleMs;
  CHECK(!probes.monitor.due(station.now + 59999) && probes.monitor.due(idle));
  CHECK(probes.send(idle).outcome == WifiConnMonitor::kArpSent);
  uint64_t now = idle + kConnProbeWaitMs;
  // The original monitor ended the link on the ARP budget alone.
  for (unsigned i = 0; i < kConnProbeTries; ++i) {
    const auto result = probes.send(now);
    CHECK(result.outcome == WifiConnMonitor::kApSent && result.unanswered);
    CHECK(probes.lastBroadcast == (i >= 2));
    CHECK(staLinkLive(station.sta) && !notices.observe(station.sta).count);
    probes.complete(now);
    now += kConnProbeWaitMs;
    CHECK(!probes.monitor.due(now - 1));
  }
  CHECK(probes.send(now).outcome == WifiConnMonitor::kLost);
  CHECK(probes.arp == 1 && probes.ap == 5);
  station.now = now;
  CHECK(staConnectionLost(station.sta, kStaDiscProbeTimeout, kDot11ReasonInactivity, now));
  notices.checkDown(station.sta, kDot11ReasonInactivity);
  station.runTo(kStaDone);
  station.checkTeardown();
}

void testGatewayRepliesOnBothRings()
{
  Station station;
  ReceiveRings rings;
  join(station);
  constexpr uint8_t gatewayMac[] = {2, 0, 0, 0, 0, 9};
  uint8_t request[kConnArpBytes];
  connBuildArp(request, kStaMac, kGateway);
  constexpr uint8_t expected[] = {
      0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 2, 0, 0, 0, 0, 1, 8, 6, 0, 1, 8, 0, 6, 4, 0, 1,
      2, 0, 0, 0, 0, 1, 192, 0, 2, 5, 0, 0, 0, 0, 0, 0, 192, 0, 2, 1,
  };
  static_assert(sizeof expected == sizeof request);
  CHECK(!std::memcmp(request, expected, sizeof request));
  for (const RxRing ring : {kNormal, kRelease}) {
    uint8_t reply[kConnArpBytes];
    std::memcpy(reply, request, sizeof reply);
    std::memcpy(reply, ring == kNormal ? kStaMac : kBroadcast, 6);
    std::memcpy(reply + 6, gatewayMac, 6);
    reply[21] = 2;
    std::memcpy(reply + 22, gatewayMac, 6);
    std::memcpy(reply + 28, kGateway.gateway, 4);
    std::memcpy(reply + 32, kStaMac, 6);
    std::memcpy(reply + 38, kGateway.source, 4);
    Probes probes;
    probes.monitor.sync(1, true, 0);
    CHECK(probes.send(kConnIdleMs).outcome == WifiConnMonitor::kArpSent);
    const uint64_t now = kConnIdleMs + kConnProbeWaitMs;
    CHECK(receiveFrame(rings, probes.monitor, station.sta, reply, sizeof reply, now, ring, kStaMac) ==
          WifiConnMonitor::kNoRecovery);
    CHECK(receiveFrame(rings, probes.monitor, station.sta, reply, sizeof reply, now, ring, kApMac, 1u << 31) ==
          WifiConnMonitor::kNoRecovery);
    CHECK(probes.monitor.due(now));
    if (ring == kRelease) CHECK(probes.send(now).outcome == WifiConnMonitor::kApSent);  // late gateway reply
    CHECK(receiveFrame(rings, probes.monitor, station.sta, reply, sizeof reply, now, ring) == WifiConnMonitor::kArpReply);
    CHECK(!probes.monitor.probing() && !probes.monitor.due(now + kConnIdleMs - 1));
    CHECK(probes.send(now + kConnIdleMs).outcome == WifiConnMonitor::kArpSent);
    reply[31] ^= 1;  // another sender IP still proves AP RX without counting as the gateway's reply
    CHECK(receiveFrame(rings, probes.monitor, station.sta, reply, sizeof reply, now + kConnIdleMs, ring) ==
          WifiConnMonitor::kRecovered);
  }
  CHECK(rings.dp.st.relDelivered == 3);
  rings.checkAllBuffersPosted();
}

void testIntermittentGroupData()
{
  Station station;
  ReceiveRings rings;
  Probes probes;
  join(station);
  probes.monitor.sync(1, true, 0);
  uint8_t group[14]{1, 0, 0x5e, 0, 0, 1};
  group[12] = 0x08;
  // Twenty-five minutes with no station-addressed RX and a silent gateway.
  for (uint64_t now = 35000; now <= 25 * 60000; now += 35000) {
    CHECK(!probes.monitor.due(now));
    CHECK(receiveFrame(rings, probes.monitor, station.sta, group, sizeof group, now, kRelease) ==
          WifiConnMonitor::kNoRecovery);
  }
  CHECK(staLinkLive(station.sta) && !probes.ap && !probes.arp);
  CHECK(rings.dp.st.relDelivered == 42);
  rings.checkAllBuffersPosted();
}

void testNullData()
{
  Station station;
  ReceiveRings rings;
  Probes probes;
  join(station);
  station.sta.peerMapped = true;
  station.sta.peerId = 7;
  probes.monitor.sync(1, true, 0);
  CHECK(probes.send(kConnIdleMs).outcome == WifiConnMonitor::kArpSent);
  const uint64_t now = kConnIdleMs + kConnProbeWaitMs;
  CHECK(receiveFrame(rings, probes.monitor, station.sta, nullptr, 0, now, kNormal, nullptr, kRxDescNullData) ==
        WifiConnMonitor::kRecovered);
  CHECK(!probes.monitor.due(now + kConnIdleMs - 1) && rings.dp.st.rxNullData == 1);
}

bool receiveManagement(Station &station, WifiConnMonitor &monitor, uint64_t now, uint8_t subtype,
                       const uint8_t *dest, uint32_t freq, uint32_t status = 0)
{
  uint8_t bytes[128];
  WmiWriter writer;
  wmiBegin(writer, bytes, sizeof bytes, kWmiEvtMgmtRx);
  auto *hdr = wmiStruct(writer, kWmiTagMgmtRxHeader, 17);
  CHECK(hdr);
  wmiPut(hdr, 4, kDot11HeaderBytes + 12);
  wmiPut(hdr, 5, status);
  wmiPut(hdr, 16, freq);
  uint8_t frame[kDot11HeaderBytes + 12]{};
  dot11detail::header(frame, subtype, dest, kApMac, kApMac, 1);
  auto *data = wmiTlv(writer, kWmiTagArrayByte, sizeof frame);
  CHECK(data);
  std::memcpy(data, frame, sizeof frame);
  WmiMgmtRx rx;
  CHECK(wmiParseMgmtRx(rx, bytes + kWmiCmdHeaderBytes, wmiEnd(writer) - kWmiCmdHeaderBytes));
  return monitor.receiveManagement(rx, station.sta, now);
}

void testApProbeFallback()
{
  Station station;
  WifiConnMonitor monitor;
  join(station);
  monitor.sync(1, true, 0);
  unsigned sent = 0;
  const auto send = [&](bool broadcast) {
    CHECK(broadcast == (sent >= 2));
    uint8_t frame[kConnApProbeBytes];
    const uint32_t size = connBuildApProbe(frame, station.sta, broadcast, uint16_t(++sent));
    const uint8_t *dest = broadcast ? kBroadcast : kApMac;
    CHECK(size > kDot11HeaderBytes && frame[0] == 0x40);
    CHECK(!std::memcmp(frame + 4, dest, 6) && !std::memcmp(frame + 10, kStaMac, 6));
    CHECK(!std::memcmp(frame + 16, dest, 6));
    CHECK(frame[24] == kDot11ElementSsid && frame[25] == sizeof kSsid && !std::memcmp(frame + 26, kSsid, sizeof kSsid));
    return sent;
  };
  const auto noArp = [](const ConnProbeTarget &) { CHECK(false); return false; };
  for (unsigned i = 0; i < kConnProbeTries; ++i) {
    const uint64_t now = kConnIdleMs + i * kConnProbeWaitMs;
    CHECK(monitor.due(now) && monitor.turn(now, {}, noArp, send).outcome == WifiConnMonitor::kApSent);
    CHECK(!monitor.completeApProbe(sent, i < 2 ? 1 : 0, now));
  }
  const uint64_t at = kConnIdleMs + kConnProbeTries * kConnProbeWaitMs;
  CHECK(!receiveManagement(station, monitor, at, kDot11SubtypeProbeResponse, kStaMac, station.airFreq + 20));
  CHECK(!receiveManagement(station, monitor, at, kDot11SubtypeProbeResponse, kApMac, station.airFreq));
  CHECK(!receiveManagement(station, monitor, at, kDot11SubtypeProbeResponse, kStaMac, station.airFreq, kWmiRxStatusBad));
  CHECK(receiveManagement(station, monitor, at, kDot11SubtypeProbeResponse, kStaMac, station.airFreq));
  CHECK(!monitor.probing() && !monitor.due(at + kConnIdleMs - 1));
  CHECK(!receiveManagement(station, monitor, at + kConnIdleMs, kDot11SubtypeBeacon, kBroadcast, station.airFreq));
  CHECK(!monitor.due(at + kConnIdleMs));
}

void testTxAckVeto()
{
  ReceiveRings rings;
  Probes probes;
  dpTxSetupPeer(rings.dp, rings.io, 0, kDpPdevSingle, nullptr);
  probes.route = {};
  probes.monitor.sync(1, true, 0);
  uint64_t now = kConnIdleMs;
  for (unsigned i = 0; i < kConnProbeTries; ++i) {
    CHECK(probes.send(now).outcome == WifiConnMonitor::kApSent);
    probes.complete(now);
    now += kConnProbeWaitMs;
  }
  const auto completeTx = [&](const uint8_t *dest, uint32_t source, uint32_t reason, bool validCookie = true) {
    uint8_t frame[14]{};
    std::memcpy(frame, dest, 6);
    CHECK(dpSend(rings.dp, rings.io, frame, sizeof frame));
    const auto tx = std::find_if(rings.dp.tx, rings.dp.tx + kDpTxBuffers, [](const DpTxBuf &buf) { return buf.busy; });
    CHECK(tx != rings.dp.tx + kDpTxBuffers);
    CeRing &ring = rings.dp.txComp;
    uint8_t *entry = ring.va + 4 * *ring.theirs;
    rings.post(ring, tx->bus, kDpRbmSw0, validCookie ? uint32_t(tx - rings.dp.tx) : kDpTxBuffers, 0);
    wmiPut(entry, 2, source | reason << kDpTqmReasonShift);
    const uint32_t acked = rings.dp.st.txUnicastAcked;
    CHECK(dpPoll(rings.dp, rings.io, [](uint32_t, const uint8_t *, uint32_t) { CHECK(false); }) == 1);
    if (!validCookie) tx->busy = false;
    return rings.dp.st.txUnicastAcked != acked && probes.monitor.receiveLiveness(now);
  };
  CHECK(!completeTx(kBroadcast, kDpRelSrcTqm, 0));
  CHECK(!completeTx(kApMac, kDpRelSrcFw, 0));
  CHECK(!completeTx(kApMac, kDpRelSrcTqm, 1));
  CHECK(!completeTx(kApMac, kDpRelSrcTqm, 0, false));
  CHECK(probes.monitor.due(now));
  CHECK(completeTx(kApMac, kDpRelSrcTqm, 0));
  CHECK(!probes.monitor.due(now + kConnIdleMs - 1));

  now += kConnIdleMs;
  CHECK(probes.send(now).outcome == WifiConnMonitor::kApSent);
  CHECK(!probes.monitor.completeApProbe(probes.ap - 1, 0, now));
  CHECK(probes.monitor.completeApProbe(probes.ap, 0, now));  // directed probe ACK
  CHECK(!probes.monitor.probing() && !probes.monitor.due(now + kConnIdleMs - 1));
}

void testLocalDeferrals()
{
  Probes probes;
  probes.monitor.sync(1, true, 0);
  probes.arpAvailable = probes.apAvailable = false;
  CHECK(probes.send(kConnIdleMs).outcome == WifiConnMonitor::kDeferred);
  CHECK(!probes.monitor.probing() && !probes.monitor.due(kConnIdleMs + kConnProbeWaitMs));
  probes.apAvailable = true;
  CHECK(probes.send(2 * kConnIdleMs).outcome == WifiConnMonitor::kApSent);
  CHECK(probes.send(2 * kConnIdleMs + kConnProbeWaitMs).outcome == WifiConnMonitor::kDeferred);

  uint64_t now = 3 * kConnIdleMs + kConnProbeWaitMs;
  for (unsigned i = 0; i < 2; ++i) {
    CHECK(probes.send(now).outcome == WifiConnMonitor::kApSent);
    probes.complete(now);
    now += kConnProbeWaitMs;
  }
  CHECK(probes.send(now).outcome == WifiConnMonitor::kApSent && probes.lastBroadcast);
  CHECK(!probes.monitor.completeApProbe(probes.ap, 1, now));  // firmware could not confirm broadcast TX
  CHECK(probes.send(now + kConnProbeWaitMs).outcome == WifiConnMonitor::kDeferred);
}

void testToggleAndSleep()
{
  Probes probes;
  static_assert(kConnMonitorDefault == 0);
  probes.monitor.sync(kConnMonitorDefault, true, 0);
  CHECK(!probes.monitor.due(100 * kConnIdleMs));
  uint32_t control = connMonitorControl(kConnMonitorDefault, true);
  const uint64_t on = 100 * kConnIdleMs;
  probes.monitor.sync(control, true, on);
  CHECK(!probes.monitor.due(on + kConnIdleMs - 1));
  CHECK(probes.send(on + kConnIdleMs).outcome == WifiConnMonitor::kArpSent);
  const uint64_t toggle = on + kConnIdleMs + kConnProbeWaitMs;
  control = connMonitorControl(connMonitorControl(control, false), true);
  probes.monitor.sync(control, true, toggle);
  CHECK(!probes.monitor.probing() && !probes.monitor.due(toggle + kConnIdleMs - 1));
  CHECK(connMonitorControl(control, true) == control);
  probes.monitor.sync(control, false, toggle + kConnIdleMs);
  CHECK(!probes.monitor.due(toggle + 10 * kConnIdleMs));
  probes.monitor.sync(control, true, toggle + 10 * kConnIdleMs);
  CHECK(!probes.monitor.due(toggle + 11 * kConnIdleMs - 1));
  CHECK(probes.monitor.due(toggle + 11 * kConnIdleMs));
  probes.monitor.sync(connMonitorControl(control, false), true, toggle + 11 * kConnIdleMs);
  CHECK(!probes.monitor.due(toggle + 12 * kConnIdleMs));
}
}  // namespace

int main()
{
  testBeaconMiss();
  testKickout();
  testVdevStop();
  testFirmwareHints();
  testSilentRxDeath();
  testGatewayRepliesOnBothRings();
  testIntermittentGroupData();
  testNullData();
  testApProbeFallback();
  testTxAckVeto();
  testLocalDeferrals();
  testToggleAndSleep();
  std::puts("wifi_conn_monitor_host: all 12 scenarios passed");
}
