// SPDX-License-Identifier: BSD-2-Clause-Patent
// Build: c++ -std=c++20 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -I.. wifi_reo_wmi_stress_host.cpp -o /tmp/wifi_reo_wmi_stress_host && /tmp/wifi_reo_wmi_stress_host
#include "wifi_station_model.h"
#include "WifiBa.h"
#include "WifiHtc.h"
#include "WifiNet.h"
#include "WifiUserControl.h"
#include <map>

namespace {
using namespace wifi_test;

void testQueueDescriptorBytes()
{
  alignas(128) std::array<uint8_t, 512> queue;
  std::array<uint8_t, 512> expected{0x84, 0xef, 0xbe, 0xdd, 6, 0, 0, 0, 0x63, 0xf8, 0x01, 0x08, 0x86, 0x0a};
  for (uint32_t i = 1; i <= 3; ++i) {
    expected[128 * i] = 0x94;
    expected[128 * i + 1] = 0xef;
    expected[128 * i + 2] = 0xbe;
    expected[128 * i + 3] = uint8_t(0x9d + 0x10 * i);
  }
  queue.fill(0xff);
  reoQueueInit(queue.data(), 6, 64, 1347);
  CHECK(queue == expected);

  expected[9] = 0x08;
  expected[10] = expected[12] = expected[13] = 0;
  queue.fill(0xff);
  reoQueueInit(queue.data(), 6, 1, 0);
  CHECK(queue == expected);
  queue.fill(0xff);
  reoQueueInit(queue.data(), 6, 0, 0);
  CHECK(queue == expected);
}

void testReoCommandRing()
{
  ReceiveRings rings;
  auto &dp = rings.dp;
  auto &cmd = dp.reoCmd;
  auto &status = dp.reoStatus;
  std::map<uint32_t, uint32_t> regs;
  const ChipIo io{&regs, [](void *, uint32_t) { return 0u; }, [](void *ctx, uint32_t address, uint32_t value) {
                    (*static_cast<decltype(regs) *>(ctx))[address] = value;
                  }};
  dpProgram(dp, io);
  CHECK(cmd.words == 10 && cmd.entries == 256 && status.words == 28 && status.entries == 2048);
  CHECK(regs.at(0xa382a8) == uint32_t(cmd.bus) && regs.at(0xa382ac) == (uint32_t(cmd.bus >> 32) | 2560 << 8));
  CHECK(regs.at(0xa382b0) == 10 && regs.at(0xa382b8) == 0x43);
  CHECK(regs.at(0xa382c4) == uint32_t(cmd.theirsBus) && regs.at(0xa382c8) == uint32_t(cmd.theirsBus >> 32));
  CHECK(regs.at(0xa38aa0) == uint32_t(status.bus) && regs.at(0xa38aa4) == (uint32_t(status.bus >> 32) | 57344 << 8));
  CHECK(regs.at(0xa38aa8) == 0x151c && regs.at(0xa38ab0) == 0x40);
  CHECK(regs.at(0xa38ab4) == uint32_t(status.theirsBus) && regs.at(0xa38ab8) == uint32_t(status.theirsBus >> 32));

  const uint64_t queueBus = 0xab'1234'5680ull;
  CHECK(dpReoUpdateQueue(dp, io, 0, 64, 1347) < 0);
  CHECK(dpReoUpdateQueue(dp, io, queueBus + 1, 64, 1347) < 0);
  CHECK(dpReoUpdateQueue(dp, io, queueBus, 64, 4096) < 0);
  CHECK(dpReoUpdateQueue(dp, io, queueBus, 0, 1347) < 0 && regs.at(0xa3b020) == 0);
  std::memset(cmd.va, 0xff, cmd.entries * cmd.words * 4);
  CHECK(dpReoUpdateQueue(dp, io, queueBus, 64, 1347) == 1);
  const std::array<uint8_t, 40> bytes{0xa6, 0x92, 0, 0, 1, 0, 1, 0, 0x80, 0x56, 0x34, 0x12,
                                      0xab, 0, 4, 4, 0, 0, 0, 0, 0x3f, 0x60, 0xa8, 0};
  CHECK(std::equal(bytes.begin(), bytes.end(), cmd.va) && regs.at(0xa3b020) == 10);
  for (uint32_t i = 1; i < cmd.entries - 1; ++i) CHECK(dpReoUpdateQueue(dp, io, queueBus, 1, 0) == int(i + 1));
  uint8_t *last = cmd.va + 40 * (cmd.entries - 1);
  CHECK(dpReoUpdateQueue(dp, io, queueBus, 1, 0) == 0);
  CHECK(regs.at(0xa3b020) == 2550 && std::all_of(last, last + 40, [](uint8_t byte) { return byte == 0xff; }));
  *cmd.theirs = 20;
  CHECK(dpReoUpdateQueue(dp, io, queueBus, 1, 0) == 256 && regs.at(0xa3b020) == 0);
  CHECK(wmiGet(last, 1) == 0x10100 && wmiGet(last, 5) == 1);
  CHECK(dpReoUpdateQueue(dp, io, queueBus, 64, 4095) == 1 && regs.at(0xa3b020) == 10);
  CHECK(wmiGet(cmd.va, 5) == 0x01ffe03f);

  status.ours = status.entries - 1;
  uint8_t *statusLast = status.va + 112 * status.ours;
  wmiPut(statusLast, 0, 172 << 1);
  wmiPut(statusLast, 1, 0xffffffff);   // padding, deliberately resembles a failed status
  wmiPut(statusLast, 2, 256);
  wmiPut(status.va, 0, 172 << 1);
  wmiPut(status.va, 2, 1 | 2 << 26);
  *status.theirs = 28;
  const auto noDelivery = [](uint32_t, const uint8_t *, uint32_t) { CHECK(false); };
  CHECK(dpPoll(dp, io, noDelivery) == 2 && dpPoll(dp, io, noDelivery) == 0);
  CHECK(dp.st.reoUpdateStatuses == 2 && dp.st.reoUpdateFailures == 1 && regs.at(0xa3b0ac) == 28);
}

void testReleaseAccounting()
{
  ReceiveRings rings;
  auto &dp = rings.dp;
  auto &rx = rings.rx;
  uint32_t releasedFrames = 0;
  const auto deliver = [&](uint32_t kind, const uint8_t *frame, uint32_t length) {
    CHECK(kind == kDpRxEthernet && length == ReceiveRings::kFrameBytes && frame[0] == 1 && frame[12] == 8);
    ++releasedFrames;
  };
  const auto post = [&](uint32_t cookie, uint64_t bus, uint32_t release) {
    uint8_t *entry = dp.rel3.va + *dp.rel3.theirs * 4;
    rings.post(dp.rel3, bus, rx.rbm, cookie, 0);
    wmiPut(entry, 2, release);
  };
  for (uint32_t round = 0; round < 128; ++round) {
    for (uint32_t kind = 0; kind < 3; ++kind) {
      const uint32_t cookie = rings.takeBuffer();
      uint8_t *buffer = rx.refillVa[cookie];
      std::memset(buffer, 0, kRxBufferBytes);
      wmiPut(buffer + kRxDescInfo5, 0, kRxDescFirstMsdu | kRxDescLastMsdu);
      wmiPut(buffer + kRxDescInfo10, 0, ReceiveRings::kFrameBytes);
      wmiPut(buffer + kRxDescInfo11, 0, kRxDecapEthernet << kRxDescDecapShift);
      wmiPut(buffer + kRxDescInfo14, 0, kRxDescMsduDone);
      buffer[kRxDescBytes] = kind == 0 ? 1 : 2;
      buffer[kRxDescBytes + 12] = 8;
      if (kind != 0) wmiPut(buffer + kRxDescInfo13, 0, (1u << 29) | (kind == 1 ? kRxDescMcbc : 0));
      post(cookie, rx.refillBus[cookie], kind == 0 ? kDpRelSrcReo : kDpRelSrcRxdma | 3 << 19);
    }
    post(0, rx.refillBus[0] + 128, kDpRelSrcFw);  // foreign address using a valid cookie
    CHECK(dpPoll(dp, rings.io, deliver) == 4 && dpPoll(dp, rings.io, deliver) == 0);
    rings.checkAllBuffersPosted();
  }
  const auto &st = dp.st;
  CHECK(st.relEntries == 512 && st.relRecycled == 384 && st.relOther == 128);
  CHECK(st.relDelivered == 128 && releasedFrames == 128 && st.relReoError[0] == 128);
  CHECK(st.relBySource[kDpRelSrcReo] == 128 && st.relBySource[kDpRelSrcRxdma] == 256 && st.relBySource[kDpRelSrcFw] == 128);
  CHECK(st.relRxdmaError[3] == 256 && st.relGroup == 256 && st.relUnicast == 128);
  CHECK(st.relRecorded == kDpRelRecords && st.rel[1].info13 == 0x20000004 && st.rel[2].info13 == 0x20000000);
  CHECK(!st.rel[3].descRead && dp.rel3.ours == 0 && *dp.rel3.theirs == 0);
  std::printf("Release: %u entries, %u recycled, %u delivered, %u RXDMA decrypt errors\n", st.relEntries, st.relRecycled,
              st.relDelivered, st.relRxdmaError[3]);
}

// The firmware model classifies sequence numbers. dpPoll sees completions
// from the selected ring and owns the host-side buffer lifecycle.
struct SequenceWindow {
  uint32_t next = kReoQueueSsnMask - 16;
  uint32_t wraps = 0;

  uint32_t take()
  {
    const uint32_t seq = next;
    next = (next + 1) & kReoQueueSsnMask;
    if (!next) ++wraps;
    return seq;
  }

  uint32_t dropStatus(uint32_t seq) const
  {
    constexpr uint32_t kDuplicate = 4, kOutsideWindow = 7;
    const uint32_t ahead = (seq - next) & kReoQueueSsnMask;
    CHECK(ahead == kReoQueueSsnMask || ahead >= kBaWindowMax);
    return (ahead == kReoQueueSsnMask ? kDuplicate : kOutsideWindow) << kDpReoErrShift;
  }

};

void testRingExhaustion()
{
  constexpr uint32_t rounds = 64, rxBurst = kDpReoEntries - 1, excBurst = kDpReoExcEntries - 1;
  constexpr uint32_t linksPerBurst = 2, buffersPerLink = 3, poolSize = kRxRefillEntries - 1;
  constexpr uint32_t firstExceptions = excBurst + linksPerBurst * (buffersPerLink - 1);
  constexpr uint32_t heldCount = poolSize - rxBurst - firstExceptions;
  static_assert(heldCount > 0 && heldCount + 1 <= excBurst && buffersPerLink <= kDpMsdusPerLink);
  static_assert(rounds * rxBurst > 10000 && rounds * (poolSize - rxBurst) > 10000);

  ReceiveRings rings;
  SequenceWindow sequence;
  auto &dp = rings.dp;
  auto &rx = rings.rx;
  uint32_t packetsDelivered = 0, burstDrops = 0;
  rings.checkAllBuffersPosted();
  for (uint32_t round = 0; round < rounds; ++round) {
    const auto old = dp.st;
    uint32_t expectedSeq = sequence.next;
    for (uint32_t packet = 0; packet < rxBurst; ++packet)
      rings.postReceive(rings.takeBuffer(), sequence.take());

    const uint32_t duplicate = (sequence.next - 1) & kReoQueueSsnMask;
    const uint32_t outside = (sequence.next + kBaWindowMax) & kReoQueueSsnMask;
    for (uint32_t i = 0; i < linksPerBurst; ++i) {
      const uint32_t index = round * linksPerBurst + i;
      CHECK(index < dp.linkDescs);
      uint8_t *link = dp.linkVa + index * kDpLinkDescBytes;
      for (uint32_t m = 0; m < buffersPerLink; ++m) {
        const uint32_t cookie = rings.takeBuffer();
        httdetail::putBuffer(link + kDpLinkMsduAt + m * kDpLinkMsduBytes, rx.refillBus[cookie], rx.rbm, cookie);
      }
      const uint32_t status = sequence.dropStatus(i == 0 ? duplicate : outside) | kDpReoBufTypeLinkDesc;
      rings.post(dp.reoExc, dp.linkBus + index * kDpLinkDescBytes, kDpRbmIdleDescDev0, index, status);
    }
    for (uint32_t i = linksPerBurst; i < excBurst; ++i) {
      const uint32_t cookie = rings.takeBuffer();
      rings.post(dp.reoExc, rx.refillBus[cookie], rx.rbm, cookie, sequence.dropStatus(i % 2 == 0 ? duplicate : outside));
    }

    // Firmware already owns these buffers when both completion rings fill.
    std::array<uint32_t, heldCount> held{};
    for (auto &cookie : held) cookie = rings.takeBuffer();
    CHECK(httRefillFree(rx) == poolSize);
    const auto &refill = rx.ring[kHttRefill];
    CHECK(*refill.head == *refill.tail);
    const uint32_t excHead = *dp.reoExc.theirs, rxHead = *dp.reo.theirs;
    CHECK(!rings.tryPost(dp.reoExc, rx.refillBus[held[0]], rx.rbm, held[0], sequence.dropStatus(outside)));
    CHECK(!rings.tryPost(dp.reo, rx.refillBus[held[0]], rx.rbm, held[0], 0));
    CHECK(*dp.reoExc.theirs == excHead && *dp.reo.theirs == rxHead);
    for (uint32_t i = 0; i < 32; ++i) {
      uint32_t cookie = poolSize;
      CHECK(!rings.tryTakeBuffer(cookie) && cookie == poolSize);
      ++burstDrops;
    }

    const auto deliver = [&](uint32_t kind, const uint8_t *bytes, uint32_t size) {
      CHECK(kind == kDpRxEthernet && size == ReceiveRings::kFrameBytes);
      CHECK(wmiGet(bytes + 14, 0) == expectedSeq);
      expectedSeq = (expectedSeq + 1) & kReoQueueSsnMask;
      ++packetsDelivered;
    };
    CHECK(dpPoll(dp, rings.io, deliver) == rxBurst + excBurst);
    CHECK(expectedSeq == sequence.next && packetsDelivered == (round + 1) * rxBurst);
    CHECK(dp.st.excBufRecycled == old.excBufRecycled + firstExceptions);
    CHECK(dp.st.excBufOther == old.excBufOther && httRefillFree(rx) == heldCount);
    CHECK(rings.doorbells[0] == excHead && rings.doorbells[1] == rxHead && dp.reo.ours * dp.reo.words == rxHead);
    // WBM consumes the two link return commands before the next host turn.
    auto &release = dp.linkReturn;
    for (uint32_t i = 0; i < linksPerBurst; ++i) {
      const uint32_t slot = (round * linksPerBurst + i) % release.entries;
      const uint8_t *entry = release.va + slot * release.words * 4;
      CHECK(wmiGet(entry, 1) >> 12 == round * linksPerBurst + i && wmiGet(entry, 2) == 0x44);
    }
    *release.theirs = release.ours * release.words;

    // The first held buffer completes twice. Space remains on the refill
    // ring after its first completion, so the duplicate check must reject it.
    for (uint32_t i = 0; i < held.size(); ++i) {
      const auto cookie = held[i];
      const uint32_t status = sequence.dropStatus(i % 2 == 0 ? duplicate : outside);
      rings.post(dp.reoExc, rx.refillBus[cookie], rx.rbm, cookie, status);
      if (i == 0) rings.post(dp.reoExc, rx.refillBus[cookie], rx.rbm, cookie, status);
    }
    const auto noDelivery = [](uint32_t, const uint8_t *, uint32_t) { CHECK(false); };
    CHECK(dpPoll(dp, rings.io, noDelivery) == heldCount + 1);
    CHECK(dpPoll(dp, rings.io, noDelivery) == 0);
    CHECK(dp.st.excLinks == old.excLinks + linksPerBurst && !dp.st.excLinkForeign);
    CHECK(dp.st.excEntries == old.excEntries + excBurst + heldCount + 1);
    CHECK(dp.st.excBufRecycled == old.excBufRecycled + poolSize - rxBurst);
    CHECK(dp.st.excBufOther == old.excBufOther + 1);
    CHECK(dp.st.lastErrorCode == (sequence.dropStatus(heldCount % 2 ? duplicate : outside) >> kDpReoErrShift));
    CHECK(dp.st.rxRecycled == packetsDelivered && !dp.st.rxRecycleFull && !dp.st.rxBadCookie);
    CHECK(rings.doorbells[0] == *dp.reoExc.theirs && dp.reoExc.ours * dp.reoExc.words == *dp.reoExc.theirs);
    rings.checkAllBuffersPosted();
  }
  CHECK(dp.exceptionLinksReturned == rounds * linksPerBurst && dp.exceptionLinksConsumed == rounds * linksPerBurst);
  CHECK(dp.exceptionReturnFull == 0);
  CHECK(rings.consumed == rounds * poolSize && sequence.wraps > 1 && burstDrops == rounds * 32);
  std::printf("REO: %u buffers recycled, %u received, %u exception drops, %u burst drops\n",
              rings.consumed, packetsDelivered, dp.st.excBufRecycled, burstDrops);
}

void testMalformedWmi(Station &station)
{
  auto &sta = station.sta;
  const auto before = sta.events;
  const auto kickouts = sta.kickouts;
  const auto reject = [&](const auto &message) {
    const auto bytes = uint32_t(message.size());
    if (bytes < kWmiCmdHeaderBytes) {
      CHECK(wmiEventId(message.data(), bytes) == 0);
      return;
    }
    CHECK(!staOnEvent(sta, wmiEventId(message.data(), bytes), message.data() + kWmiCmdHeaderBytes,
                      bytes - kWmiCmdHeaderBytes, station.now));
    CHECK(sta.step == kStaAssociated && sta.vdevUp && !sta.disconnect && sta.kickouts == kickouts && !sta.outLength);
  };

  std::array<uint8_t, 20> roam{};
  WmiWriter writer;
  wmiBegin(writer, roam.data(), roam.size(), kWmiEvtRoam);
  auto *fixed = wmiStruct(writer, kWmiTagRoamEvent, 3);
  CHECK(fixed && wmiEnd(writer) == roam.size());
  wmiPut(fixed, 1, kWmiRoamReasonBeaconMiss);
  // Allocate each prefix at its exact size so ASan can see overreads.
  for (size_t n = 0; n < roam.size(); ++n) reject(std::vector<uint8_t>(roam.begin(), roam.begin() + n));
  auto malformed = roam;
  wmiPut(malformed.data() + kWmiCmdHeaderBytes, 0, uint32_t(kWmiTagRoamEvent) << kWmiTlvTagShift);
  reject(malformed);
  wmiPut(malformed.data() + kWmiCmdHeaderBytes, 0, uint32_t(kWmiTagRoamEvent) << kWmiTlvTagShift | kWmiTlvLenMask);
  reject(malformed);
  malformed = roam;
  wmiPut(malformed.data(), 0, kWmiCmdIdMask);
  reject(malformed);

  // A child header at the end of an array may not borrow bytes from the
  // following outer TLV, even though the whole message is in bounds.
  std::array<uint8_t, 16> nested{};
  wmiBegin(writer, nested.data(), nested.size(), kWmiEvtRoam);
  auto *child = wmiTlv(writer, kWmiTagArrayStruct, kWmiTlvHeaderBytes);
  CHECK(child && wmiTlv(writer, kWmiTagArrayByte, 0) && wmiEnd(writer) == nested.size());
  wmiPut(child, 0, uint32_t(kWmiTagRoamEvent) << kWmiTlvTagShift | 4u);
  const uint8_t *outer = nested.data() + kWmiCmdHeaderBytes;
  uint32_t remaining = nested.size() - kWmiCmdHeaderBytes;
  WmiTlvRef array, inner, following;
  CHECK(wmiNext(outer, remaining, array) && array.tag == kWmiTagArrayStruct && array.length == kWmiTlvHeaderBytes);
  const uint8_t *at = array.value;
  uint32_t left = array.length;
  CHECK(!wmiNext(at, left, inner) && at == array.value && left == array.length && !inner.value);
  CHECK(wmiNext(outer, remaining, following) && following.tag == kWmiTagArrayByte && !following.length && !remaining);
  reject(nested);
  CHECK(sta.events == before + roam.size() - kWmiCmdHeaderBytes + 4);
}

void testMalformedHtt(HttRx &rx, uint32_t generation)
{
  constexpr uint32_t statusBytes = 12, endpoint = 1;
  std::array<uint8_t, kHtcHeaderBytes + statusBytes> status{};
  wmiPut(status.data(), 0, statusBytes << kHtcHdrLengthShift | endpoint);
  uint8_t *payload = status.data() + kHtcHeaderBytes;
  wmiPut(payload, 0, generation << 16 | kHttT2hPeerMap);
  std::memcpy(payload + 4, kApMac, sizeof kApMac);

  Htc htc;
  htc.ep[endpoint].used = true;
  for (size_t n = 0; n < status.size(); ++n) {
    const std::vector<uint8_t> truncated(status.begin(), status.begin() + n);
    const auto receive = htcReceive(htc, truncated.data(), uint32_t(truncated.size()));
    CHECK(receive.kind == kHtcBad && !receive.payload && !receive.length);
  }
  CHECK(htc.badLength == status.size() && !htc.rx && !htc.ep[endpoint].received);
  const auto valid = htcReceive(htc, status.data(), status.size());
  CHECK(valid.kind == kHtcPayload && valid.length == statusBytes);
  httReceive(rx, valid.payload, valid.length);
  const auto eventCount = rx.peerEvents, messages = rx.t2hMessages;
  const auto *peer = httPeerMapOf(rx, 0, kApMac);
  CHECK(peer && peer->peerId == generation);

  for (uint32_t n = 0; n < statusBytes; ++n) {
    const std::vector<uint8_t> truncated(payload, payload + n);
    httReceive(rx, truncated.data(), n);
  }
  const std::array<uint8_t, 4> unknown{0xff, 0, 0, 0};
  httReceive(rx, unknown.data(), unknown.size());
  CHECK(rx.t2hMessages == messages + statusBytes - 4 + 1); // complete headers may update telemetry
  CHECK(!rx.versionSeen && !rx.peerUnmaps && rx.peerMaps == generation && rx.peerEvents == eventCount);
  CHECK(httPeerMapOf(rx, 0, kApMac) == peer && peer->peerId == generation);
}

void testRejoin()
{
  constexpr uint32_t losses = 64;
  Station station;
  ReceiveRings rings;
  WifiUserControl intent;
  const auto joinIntent = intent.read();
  WifiJoinRequest profileMode;
  piano_wifi_profile profile{};
  profile.ssid_len = sizeof kSsid;
  profile.security = PianoWifiSecWpa2Psk;
  std::memcpy(profile.ssid, kSsid, sizeof kSsid);
  NetKeys keys;
  NetQueue tx;
  const uint32_t joinQueueBytes = reoPoolRound(stadetail::kStaReoqBytes);
  std::vector<uint8_t> queueMemory((losses + 1) * joinQueueBytes, 0xff);
  ReoPool reo;
  reoPoolInit(reo, queueMemory.data(), 0x24000000, uint32_t(queueMemory.size()));
  std::array<uint64_t, kBaTids> agreements{};
  uint64_t lastQueue = 0;
  uint32_t received = 0, closedDrops = 0;
  uint32_t lossCause = kStaDiscNone;
  station.hearBeacon();

  const auto drainClosedPort = [&](uint32_t oldGeneration) {
    const auto drop = [&](uint32_t kind, const uint8_t *data, uint32_t length) {
      CHECK(staAppleAssociateResult(station.sta) != 1);
      CHECK(kind == kDpRxEthernet && length == ReceiveRings::kFrameBytes && wmiGet(data + 14, 0) == oldGeneration);
      ++closedDrops;
    };
    CHECK(dpPoll(rings.dp, rings.io, drop) == 1 && closedDrops == oldGeneration);
    CHECK(dpPoll(rings.dp, rings.io, drop) == 0);
    rings.checkAllBuffersPosted();
  };
  for (uint32_t generation = 1; generation <= losses + 1; ++generation) {
    CHECK(intent.read() == joinIntent && intent.allowed(joinIntent) && profileMode.canStart(station.now));
    CHECK(std::all_of(agreements.begin(), agreements.end(), [](uint64_t bus) { return bus == 0; }));
    const bool kickoutEnds = generation % 2 == 0;
    station.begin(profile, lossCause != kStaDiscNone, kickoutEnds);
    CHECK(!staAppleAssociateResult(station.sta));
    if (lossCause) {
      station.runTo(kStaRescan);
      if (lossCause == kStaDiscBeaconMiss) drainClosedPort(generation - 1);
      station.finishScan(true);
    }
    station.joined();
    CHECK(station.sta.scanFirstDone == (lossCause != kStaDiscNone));
    testMalformedWmi(station);
    testMalformedHtt(rings.rx, generation);

    // Simulate the supplicant completing keys and authorizing this port.
    piano_wifi_8021x_key key{};
    key.generation = generation;
    key.key_len = 16;
    std::fill_n(key.key, key.key_len, uint8_t(generation));
    const auto install = [&](bool group, uint32_t seq) {
      key.group = group;
      CHECK(netKeysOffer(keys, key, seq));
      uint32_t next = 0;
      const auto *pending = netKeysNext(keys, &next);
      CHECK(pending && pending->group == group && pending->generation == generation && next == seq);
      netKeysSent(keys, group, station.now);
    };
    install(false, generation * 4);
    CHECK(netKeysDone(keys, true) == generation * 4);
    install(true, generation * 4 + 1);
    CHECK(netKeysDone(keys, true) == generation * 4 + 1);
    CHECK(!staAppleAssociateResult(station.sta));
    station.sta.authorized = true;
    CHECK(staAppleAssociateResult(station.sta) == 1);

    const uint32_t tid = generation % kBaTids, ssn = (kReoQueueSsnMask - generation) & kReoQueueSsnMask;
    const auto agreement = baDecide({.tid = uint8_t(tid), .immediate = true, .window = kBaWindowMax}, kBaModeAccept);
    CHECK(agreement.accept && agreement.window == kBaWindowMax);
    uint8_t *joinQueues = nullptr;
    uint64_t joinBus = 0;
    bool wrapped = true;
    CHECK(reoPoolTake(reo, stadetail::kStaReoqBytes, &joinQueues, &joinBus, &wrapped));
    const uint32_t offset = stadetail::reoqOffset(tid);
    uint8_t *queue = joinQueues + offset;
    agreements[tid] = joinBus + offset;
    CHECK(!wrapped && agreements[tid] > lastQueue);
    lastQueue = agreements[tid];
    reoQueueInit(queue, tid, 1, 0);
    std::array<uint8_t, kReoQueueQosBytes> initial;
    std::copy_n(queue, initial.size(), initial.begin());
    auto &cmd = rings.dp.reoCmd;
    for (uint32_t sequence : {0u, ssn}) {
      const uint8_t *entry = cmd.va + cmd.ours * cmd.words * 4;
      CHECK(dpReoUpdateQueue(rings.dp, rings.io, agreements[tid], agreement.window, sequence) > 0);
      CHECK(wmiGet(entry, 2) == agreements[tid] && wmiGet(entry, 5) == (63u | sequence << 13));
      *cmd.theirs = cmd.ours * cmd.words;

      uint8_t wmi[64];
      WmiWriter writer;
      const uint32_t length = assocBuildReorderQueueSetup(writer, wmi, sizeof wmi, 0, kApMac, tid, agreements[tid], agreement.window);
      uint32_t bytes = 0;
      const uint8_t *payload = wmiFind(wmi + kWmiCmdHeaderBytes, length - kWmiCmdHeaderBytes, kWmiTagReorderQueueSetupCmd, &bytes);
      CHECK(payload && bytes == 36 && wmiGet(payload, 3) == tid && wmiGet(payload, 4) == wmiGet(entry, 2));
      CHECK(wmiGet(payload, 7) == 1 && wmiGet(payload, 8) == agreement.window);
      CHECK(reo.takes == generation && std::equal(initial.begin(), initial.end(), queue));
    }

    const auto deliver = [&](uint32_t kind, const uint8_t *data, uint32_t length) {
      CHECK(staAppleAssociateResult(station.sta) == 1);
      CHECK(kind == kDpRxEthernet && length == ReceiveRings::kFrameBytes);
      CHECK(wmiGet(data + 14, 0) == generation);
      ++received;
    };
    rings.postReceive(rings.takeBuffer(), generation);
    CHECK(dpPoll(rings.dp, rings.io, deliver) == 1 && received == generation);
    if (generation > losses) break;

    // Leave an RX completion pending at the loss edge, and a rekey both
    // in flight and queued. Time advances on the model's logical clock.
    rings.postReceive(rings.takeBuffer(), generation);
    install(true, generation * 4 + 2);
    CHECK(netKeysOffer(keys, key, generation * 4 + 3));
    std::array<uint8_t, ReceiveRings::kFrameBytes> outgoing{};
    CHECK(netQueuePut(tx, outgoing.data(), outgoing.size(), false));
    station.now += 10000;
    station.event(kWmiEvtPeerStaKickout, kWmiTagPeerStaKickoutEvent, {0, 0, 1, 0}, 0);
    if (!kickoutEnds) {
      CHECK(station.sta.kickouts == 1 && staAppleAssociateResult(station.sta) == 1);
      station.event(kWmiEvtRoam, kWmiTagRoamEvent, {0, kWmiRoamReasonBeaconMiss, 0});
    }
    lossCause = station.sta.disconnect;
    CHECK(lossCause == (kickoutEnds ? kStaDiscKickout : kStaDiscBeaconMiss));
    CHECK(station.sta.step == kStaTeardown && staAppleAssociateResult(station.sta) == 2);

    netKeysReset(keys);
    netQueueClear(tx);
    CHECK(!keys.pairwiseDone && !keys.inFlight && !keys.groupWaiting && !keys.pairwiseWaiting);
    const auto zero = [](uint8_t byte) { return byte == 0; };
    CHECK(std::all_of(std::begin(keys.group.key), std::end(keys.group.key), zero));
    CHECK(std::all_of(std::begin(keys.pairwise.key), std::end(keys.pairwise.key), zero));
    CHECK(!netKeysNext(keys, nullptr));
    CHECK(!netKeysDone(keys, true) && keys.installed == generation * 2 && !netQueuePeek(tx));
    // Alternate draining the old completion during teardown and during
    // the next directed scan, before the new port opens.
    if (kickoutEnds) drainClosedPort(generation);
    station.runTo(kStaDone);
    station.checkTeardown();
    CHECK(!station.sta.deauthSent);
    // The firmware model discards its BA binding on the peer-delete exchange.
    CHECK(std::count(station.commands.begin(), station.commands.end(), kWmiCmdPeerDelete) == 1);
    agreements[tid] = 0;
    const uint32_t oldFreq = station.airFreq;
    station.airFreq = oldFreq == 5180 ? 5200 : 5180;
    CHECK(station.scan.count == 1 && station.scan.entries[0].freq == oldFreq);
  }
  CHECK(received == losses + 1 && closedDrops == losses && reo.takes == losses + 1 && !reo.wraps);
  rings.checkAllBuffersPosted();
  std::printf("Rejoin: %u recoveries, %u old completions drained with the port closed, WMI/HTT boundary checks passed\n",
              losses, closedDrops);
}
}  // namespace

int main()
{
  testQueueDescriptorBytes();
  testReoCommandRing();
  testReleaseAccounting();
  testRingExhaustion();
  testRejoin();
  std::puts("wifi_reo_wmi_stress_host: 5 scenarios passed");
}
