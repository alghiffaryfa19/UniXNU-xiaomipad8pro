// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include "WifiAssocSnapshot.h"
#include "WifiUserControl.h"

namespace pianowifi {

inline piano_wifi_availability availabilityState(const WifiUserControl &owner, bool usable, bool needsReady, bool confirmPark)
{
  const uint32_t user = owner.read();
  const uint32_t serial = WifiUserControl::serial(user);
  if (!confirmPark) return {usable ? kWifiAvailUsable : kWifiAvailUnusable, serial};
  if (user & WifiUserControl::kCycle) return {kWifiAvailTransition, serial};
  if (!WifiUserControl::power(user))
    return {usable || owner.pending(user) ? kWifiAvailTransition : kWifiAvailParked, serial};
  if (needsReady) return {kWifiAvailTransition, serial};
  return {usable ? kWifiAvailUsable : kWifiAvailUnusable, serial};
}

// The Apple80211 front end observes this under the same lock that orders its
// event posts. The radio's SET19 intent cannot change between observation and post.
class WifiAvailRetry {
 public:
  enum class Post { None, Unavailable, Available, ParkRetry, ReplayUnavailable, ReplayAvailable };
  static constexpr uint64_t kEdgeDwellMs = 500;
  static constexpr uint64_t kDwellMs = 1000;
  static constexpr uint64_t kMaxDwellMs = 3000;

  struct Counters {
    uint64_t avail0_posts = 0, avail0_retries = 0, avail1_posts = 0, avail_post_errors = 0, edge_replays = 0;
    uint32_t park_serial = 0;
  };

  static bool available(Post post) { return post == Post::Available || post == Post::ReplayAvailable; }

  Post next(piano_wifi_availability radio, uint64_t now, bool adopted, int posted, bool force)
  {
    if (radio.phase != kWifiAvailParked || radio.stop_serial != fCounters.park_serial) fPending = false;
    if (radio.phase != kWifiAvailUsable && radio.phase != kWifiAvailUnusable) fEdgePending = false;
    if (!adopted) return Post::None;
    if (radio.phase == kWifiAvailTransition) {
      fSawTransition = true;
      return Post::None;
    }
    const bool resumed = fSawTransition;
    fSawTransition = false;
    if (radio.phase == kWifiAvailParked) {
      if (!fSawPark || radio.stop_serial != fCounters.park_serial) {
        fSawPark = fPending = true;
        fCounters.park_serial = radio.stop_serial;
        fInitialPostMs = now;
        return Post::Unavailable;
      }
      const uint64_t elapsed = now - fInitialPostMs;
      if (!fPending || elapsed < kDwellMs) return Post::None;
      fPending = false;
      return elapsed <= kMaxDwellMs ? Post::ParkRetry : Post::None;
    }
    const bool usable = radio.phase == kWifiAvailUsable;
    // A quick OFF/ON can cancel a replay without ever announcing a park.
    // Announce the fresh pass even if its value matches the previous attempt.
    if (force || resumed || posted != int(usable)) {
      fEdgePending = true;
      fEdgePostedMs = now;
      return usable ? Post::Available : Post::Unavailable;
    }
    const uint64_t elapsed = now - fEdgePostedMs;
    if (!fEdgePending || elapsed < kEdgeDwellMs) return Post::None;
    fEdgePending = false;
    // A successful kernel post does not guarantee a listener received the event.
    // airportd ignores an equal value if it did. Recheck the live phase on this poll.
    if (elapsed > kMaxDwellMs) return Post::None;
    return usable ? Post::ReplayAvailable : Post::ReplayUnavailable;
  }

  void recordPost(Post post, int error)
  {
    if (available(post)) ++fCounters.avail1_posts;
    else ++fCounters.avail0_posts;
    if (post == Post::ParkRetry) ++fCounters.avail0_retries;
    if (post == Post::ReplayAvailable || post == Post::ReplayUnavailable) ++fCounters.edge_replays;
    if (error) ++fCounters.avail_post_errors;
  }

  const Counters &counters() const { return fCounters; }

 private:
  Counters fCounters;
  uint64_t fInitialPostMs = 0, fEdgePostedMs = 0;
  bool fSawPark = false, fPending = false, fEdgePending = false, fSawTransition = false;
};

}  // namespace pianowifi
