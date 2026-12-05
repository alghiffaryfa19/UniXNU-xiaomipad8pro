// SPDX-License-Identifier: BSD-2-Clause-Patent
// PianoWifiEthernet's TX pull model (2026-11-30, docs/drivers/wifi.md section 5.2 B): en0's output moved from the
// IONetworkingFamily push model (outputPacket answers ENOBUFS on a full TX ring, which a push-model interface never turns
// into a flow advisory — Network.framework/QUIC retried in a tight loop, host-checks/20261130-clock-spin ANALYSIS.md B)
// onto the family's pull model: outputStart pulls frames one at a time while PianoWifi's TX ring has room, a full ring
// stops the pull (kIOReturnNoResources, the rest stays in the family's classq: backpressure and FADV_FLOW_CONTROLLED for
// the sending socket) and the completions' signalOutputThread restarts it.
//
// This header is the model of that contract, shared by the kext (PianoWifiEthernet drives it from outputStart, outputPacket
// and netSent) and the host test (tests/tx_pull_host.cpp, against WifiNet.h's real ring). No IOKit here; nothing locks —
// the kext reaches the fields with __atomic builtins (the family's output thread and PianoWifi's thread meet on them).
#pragma once
#include <stddef.h>
#include <stdint.h>

namespace pianowifi {

// The family's driver queue length given to configureOutputPullModel: two depths of PianoWifi's 128-slot TX ring
// (WifiNet.h kNetQueueSlots), so the classq never starves a pull that has ring room, while the flow advisory still
// engages once the queue is what backs the socket.
constexpr uint32_t kTxPullQueueSlots = 256;

// What piano_wifi_net_send answers when the TX ring is full (ENOBUFS; with the boundary's room probe, piano_wifi_net_tx_room,
// only a race with the ring's other writer still reaches it — and that one raced frame keeps the push path's drop accounting).
constexpr int kTxPullRingFull = 55;

struct TxPullModel {
  // Fixed at the interface's attach (boot arg piano-wifi-tx-pull, default 1): 0 is the push model as before
  // (outputPacket answers the errno, the family never flow-controls), 1 the pull model.
  uint32_t mode = 1;
  bool configured = false;          // the family accepted configureOutputPullModel (only then does outputStart run)
  bool reserve = false;             // piano-wifi-tx-reserve=1 reserves a slot before each dequeue
  uint64_t outputStartCalls = 0;    // the family's calls into outputStart
  uint64_t dequeued = 0;            // frames taken from the family's classq
  uint64_t fullStops = 0;           // outputStart stopped because the ring was full (one per stop: the room said 0 before a
                                    // dequeue, or a send raced to a full ring)
  uint64_t signals = 0;             // signalOutputThread calls made (at most one per transmit turn that freed a slot)
  uint64_t turns = 0;               // the completions' notifications that reached the model (with or without a signal)

  void configure(uint32_t bootArg, uint32_t reserveArg = 0)
  {
    mode = bootArg ? 1u : 0u;
    configured = mode != 0;
    reserve = reserveArg == 1;
  }
  bool active() const { return mode != 0 && configured; }
  bool reserveBeforeDequeue() const { return active() && reserve; }

  // The pull loop's condition: keep taking frames while the driver has not hit the ring's fullness — `ringFull` set by the
  // boundary's room probe (piano_wifi_net_tx_room said 0: stop before a dequeue) or by a send that raced to a full ring
  // (ENOBUFS). (The family calls outputStart again only after signalOutputThread — its classq holds the rest and gives the
  // sending socket the flow advisory.)
  bool wantFrame(bool ringFull) const { return active() && !ringFull; }

  // A transmit turn freed at least one ring slot (one call per such turn, never per frame). True when the driver must
  // call the interface's signalOutputThread: the pull is this boot's model. Once per turn is the rate limit the pull
  // needs — a stop (kIOReturnNoResources) and its restart can never miss each other, and an idle family only runs an
  // outputStart that finds its classq empty.
  bool completionTurn()
  {
    ++turns;
    if (!active()) return false;
    ++signals;
    return true;
  }

  // The one line of machdep.piano_wifi_tx_pull_state. NUL-terminated, truncated to the capacity, returns its length
  // (EndHistory::format's rules; no addresses, no identity — counts only). No stdio here: the kext's headers build their
  // lines by hand (WifiDeafJoin.h), the same for the host test.
  size_t format(char *out, size_t capacity) const
  {
    if (!out || !capacity) return 0;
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
    put("PianoWifiTxPullV1 mode=");
    num(mode);
    put(" pull=");
    num(configured ? 1u : 0u);
    put(" outstart=");
    num(outputStartCalls);
    put(" dequeued=");
    num(dequeued);
    put(" fullstops=");
    num(fullStops);
    put(" signals=");
    num(signals);
    put(" turns=");
    num(turns);
    put(" reserve=");
    num(reserveBeforeDequeue() ? 1u : 0u);
    return at;
  }
};

}  // namespace pianowifi
