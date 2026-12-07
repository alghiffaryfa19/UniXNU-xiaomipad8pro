// SPDX-License-Identifier: BSD-2-Clause-Patent
// Build: c++ -std=c++20 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -I.. wifi_avail_retry_host.cpp -o /tmp/wifi_avail_retry_host && /tmp/wifi_avail_retry_host
#include "WifiApple80211.h"
#include "WifiAvailRetry.h"
#include <cassert>
#include <cerrno>
#include <cstddef>
#include <cstdio>

namespace {
using namespace pianowifi;
namespace apple = pianowifi::a80211;

struct AirportdNode {
  uint8_t otherFields[0xc8] = {};
  uint8_t nodeAvail = 0;
  unsigned equalEvents = 0;
  unsigned set20Generation = 0;

  void receive(const apple::BsdEventPayload &payload)
  {
    assert(payload.size == 248);
    const auto &event = *static_cast<const apple::DriverAvailability *>(payload.data);
    assert(event.available <= 1);
    if (nodeAvail == event.available) {
      ++equalEvents;
      return;
    }
    nodeAvail = uint8_t(event.available);
    if (nodeAvail) ++set20Generation;
  }
};
static_assert(offsetof(AirportdNode, nodeAvail) == 0xc8);

struct Radio {
  explicit Radio(bool retryEnabled) : retryEnabled(retryEnabled) {}

  const bool retryEnabled;
  WifiUserControl owner;
  WifiBootPower bootPower;
  WifiAvailRetry retry;
  AirportdNode airportd;
  bool adopted = false, usable = true, needsReady = false;
  int dropNextValue = -1;
  int nextError = 0, posted = -1;
  unsigned ps = 0, zeroAttempts = 0, oneAttempts = 0, listenerDrops = 0;
  uint64_t now = 0;

  uint32_t setPower(bool on)
  {
    assert(bootPower.setPower(owner, on));
    if (!on) needsReady = true;
    return owner.read();
  }

  void confirmPark(uint32_t off)
  {
    assert(owner.radioStop() && !owner.radioOffConfirmed(off));
    usable = false;
    owner.radioOff(off);
    assert(owner.radioOffConfirmed(off));
  }

  void scanReady()
  {
    assert(!owner.radioStop());
    needsReady = false;
    usable = true;
    sync();
  }

  void sync(bool force = false)
  {
    using Post = WifiAvailRetry::Post;
    const auto state = availabilityState(owner, usable && !owner.radioStop(), needsReady, retryEnabled);
    const Post event = retry.next(state, now, adopted, posted, force);
    if (event == Post::None) return;
    posted = WifiAvailRetry::available(event);
    assert(state.phase != kWifiAvailTransition);
    assert(!posted || state.phase == kWifiAvailUsable);
    assert(event != Post::ParkRetry || state.phase == kWifiAvailParked);
    const auto availability = apple::driverAvailabilityRecord(posted);
    const auto payload = apple::bsdEventPayload(apple::kEvDriverAvailable, {}, false, nullptr, &availability);
    if (posted) ++oneAttempts;
    else ++zeroAttempts;
    const int result = nextError;
    nextError = 0;
    if (posted == dropNextValue && !result) {
      dropNextValue = -1;
      ++listenerDrops; // The kernel post returns 0 despite losing this listener's record.
    } else if (!result) {
      airportd.receive(payload);
    }
    retry.recordPost(event, result);
  }
};

void longOffCycle(bool retryEnabled)
{
  Radio radio(retryEnabled);
  radio.bootPower.arm();
  radio.adopted = true;
  radio.sync(true);
  assert(radio.airportd.nodeAvail == 1 && radio.airportd.set20Generation == 1);

  radio.ps = 1;
  radio.now += 140000;
  radio.sync();
  assert(radio.ps == 1 && radio.oneAttempts == 1 && radio.zeroAttempts == 0);
  radio.ps = 0;
  radio.dropNextValue = 0;
  const uint32_t first = radio.setPower(false); // PS=0 and OFF in the same command.
  radio.sync();
  assert(radio.ps == 0 && radio.zeroAttempts == (retryEnabled ? 0u : 1u));
  radio.now += 100; // Model station/scan teardown and confirmed pin readback.
  radio.confirmPark(first);
  const uint64_t retryAt = retryEnabled ? radio.now + WifiAvailRetry::kDwellMs
                                       : radio.now - 100 + WifiAvailRetry::kEdgeDwellMs;
  radio.sync();
  assert(radio.zeroAttempts == 1 && radio.listenerDrops == 1 && radio.airportd.nodeAvail == 1);
  radio.now = retryAt - 1;
  radio.sync();
  assert(radio.zeroAttempts == 1 && radio.airportd.nodeAvail == 1);
  ++radio.now;
  radio.sync();
  assert(radio.zeroAttempts == 2);
  assert(radio.airportd.nodeAvail == 0);
  assert(radio.airportd.set20Generation == 1);

  radio.now += 125000;
  radio.sync();
  radio.setPower(true);
  radio.sync(); // The fresh pass must reach usable before an available 1.
  assert(radio.oneAttempts == 1 && radio.zeroAttempts == 2);
  radio.scanReady();
  assert(radio.airportd.nodeAvail == 1 && radio.oneAttempts == 2);
  assert(radio.airportd.equalEvents == 0);
  assert(radio.airportd.set20Generation == 2);

  radio.now += 305000;
  const uint32_t second = radio.setPower(false);
  assert(WifiUserControl::serial(second) != WifiUserControl::serial(first));
  radio.confirmPark(second);
  const uint64_t secondPark = radio.now;
  radio.sync();
  assert(radio.airportd.nodeAvail == 0);
  radio.now = secondPark + WifiAvailRetry::kDwellMs;
  radio.sync(); // A delivered OFF gets at most one duplicate too.
  assert(radio.airportd.equalEvents == 1);
  radio.now = secondPark + 5000;
  radio.sync();
  radio.setPower(true);
  radio.sync();
  radio.scanReady();
  assert(radio.airportd.nodeAvail == 1 && radio.oneAttempts == 3);
  assert(radio.airportd.set20Generation == 3);
  const auto &counts = radio.retry.counters();
  assert(counts.avail0_posts == 4);
  assert(counts.avail0_retries == (retryEnabled ? 2u : 0u));
  assert(counts.avail1_posts == 3);
  assert(counts.edge_replays == (retryEnabled ? 0u : 2u));
  assert(counts.avail_post_errors == 0);
  assert(counts.park_serial == (retryEnabled ? WifiUserControl::serial(second) : 0u));
}

void quickOn(bool confirmedBeforeOn)
{
  Radio radio(true);
  radio.bootPower.arm();
  radio.adopted = true;
  radio.sync(true);
  const uint32_t off = radio.setPower(false);
  if (confirmedBeforeOn) {
    radio.confirmPark(off);
    radio.sync();
  }
  radio.now = WifiAvailRetry::kDwellMs - 1;
  radio.setPower(true);
  if (!confirmedBeforeOn) radio.confirmPark(off);
  ++radio.now;
  radio.sync(true); // Even a concurrent airportd adoption cannot publish a late OFF.
  radio.scanReady();
  radio.sync();
  assert(radio.zeroAttempts == unsigned(confirmedBeforeOn) && radio.airportd.nodeAvail == 1);
  assert(radio.retry.counters().avail0_retries == 0);
  assert(radio.airportd.set20Generation == (confirmedBeforeOn ? 2u : 1u));
}

void quickRestartAfterMissedAvailability(bool kernelError)
{
  Radio radio(true);
  radio.bootPower.arm();
  radio.adopted = true;
  if (kernelError) radio.nextError = ENOBUFS;
  else radio.dropNextValue = 1;
  radio.sync(true);
  assert(radio.oneAttempts == 1 && radio.airportd.nodeAvail == 0);

  radio.now = WifiAvailRetry::kEdgeDwellMs - 1;
  const uint32_t off = radio.setPower(false);
  radio.sync();
  radio.setPower(true);
  radio.confirmPark(off);
  radio.now += WifiAvailRetry::kMaxDwellMs;
  radio.sync(); // The restart still has no usable scan or confirmed user park to announce.
  assert(radio.zeroAttempts == 0 && radio.oneAttempts == 1);

  radio.scanReady();
  assert(radio.oneAttempts == 2 && radio.airportd.set20Generation == 1);
  radio.now += WifiAvailRetry::kEdgeDwellMs;
  radio.sync();
  radio.now += WifiAvailRetry::kEdgeDwellMs;
  radio.sync();
  assert(radio.oneAttempts == 3 && radio.retry.counters().edge_replays == 1);
  assert(radio.retry.counters().avail_post_errors == unsigned(kernelError));
}

void supersedeAndExpire()
{
  Radio radio(true);
  radio.bootPower.arm();
  radio.sync(); // No events before airportd adoption.
  assert(radio.oneAttempts == 0);
  radio.adopted = true;
  radio.sync(true);
  radio.confirmPark(radio.setPower(false));
  radio.nextError = ENOBUFS;
  radio.sync();
  assert(radio.retry.counters().avail_post_errors == 1 && radio.airportd.nodeAvail == 1);

  radio.now = WifiAvailRetry::kDwellMs - 1;
  radio.setPower(true);
  const uint32_t second = radio.setPower(false); // No event poll sees the intervening ON.
  radio.confirmPark(second);
  radio.sync();
  assert(radio.retry.counters().park_serial == WifiUserControl::serial(second));
  assert(radio.zeroAttempts == 2 && radio.airportd.nodeAvail == 0);
  ++radio.now;
  radio.sync(true);
  assert(radio.zeroAttempts == 2); // The previous cycle's deadline and adoption cannot repost.
  radio.now += WifiAvailRetry::kMaxDwellMs;
  radio.sync();
  radio.sync(true);
  assert(radio.zeroAttempts == 2 && radio.retry.counters().avail0_retries == 0);

  radio.setPower(true);
  radio.scanReady();
  radio.confirmPark(radio.setPower(false));
  radio.nextError = ENOBUFS;
  radio.sync();
  radio.now += WifiAvailRetry::kDwellMs;
  radio.nextError = ENOBUFS;
  radio.sync();
  radio.now += WifiAvailRetry::kDwellMs;
  radio.sync();
  assert(radio.zeroAttempts == 4 && radio.retry.counters().avail0_retries == 1);
  assert(radio.retry.counters().avail_post_errors == 3 && radio.airportd.nodeAvail == 1);
}

void systemPark(bool confirmedParkRetry, bool kernelError)
{
  Radio radio(confirmedParkRetry);
  radio.adopted = true;
  radio.sync(true);
  assert(radio.airportd.set20Generation == 1);
  radio.usable = false; // System sleep leaves SET19 ON.
  radio.dropNextValue = 0;
  radio.sync();
  assert(radio.zeroAttempts == 1 && radio.airportd.nodeAvail == 1);
  radio.now += WifiAvailRetry::kEdgeDwellMs;
  radio.sync();
  assert(radio.zeroAttempts == 2 && radio.airportd.nodeAvail == 0);
  assert(radio.retry.counters().park_serial == 0 && radio.retry.counters().avail0_retries == 0);
  if (kernelError) radio.nextError = ENOBUFS;
  else radio.dropNextValue = 1;
  radio.scanReady();
  assert(radio.oneAttempts == 2 && radio.airportd.set20Generation == 1);
  radio.now += WifiAvailRetry::kEdgeDwellMs - 1;
  radio.sync();
  assert(radio.oneAttempts == 2);
  ++radio.now;
  radio.sync();
  assert(radio.airportd.set20Generation == 2);
  radio.now += WifiAvailRetry::kEdgeDwellMs;
  radio.sync();
  assert(radio.zeroAttempts == 2 && radio.oneAttempts == 3 && radio.retry.counters().edge_replays == 2);
  assert(radio.retry.counters().avail_post_errors == unsigned(kernelError));
}

void phaseReplaySuperseded()
{
  Radio radio(false);
  radio.adopted = true;
  radio.sync(true);
  radio.usable = false;
  radio.sync();
  radio.now = WifiAvailRetry::kEdgeDwellMs - 1;
  radio.scanReady();
  ++radio.now;
  radio.sync(); // The previous phase's unavailable replay must never post after readiness.
  assert(radio.zeroAttempts == 1 && radio.oneAttempts == 2);
  radio.now += WifiAvailRetry::kMaxDwellMs;
  radio.sync();
  assert(radio.oneAttempts == 2 && radio.retry.counters().edge_replays == 0);
}
}  // namespace

int main()
{
  longOffCycle(false);
  longOffCycle(true);
  quickOn(false);
  quickOn(true);
  quickRestartAfterMissedAvailability(false);
  quickRestartAfterMissedAvailability(true);
  supersedeAndExpire();
  systemPark(false, false);
  systemPark(false, true);
  systemPark(true, false);
  systemPark(true, true);
  phaseReplaySuperseded();
  std::puts("wifi_avail_retry_host: all passed");
}
