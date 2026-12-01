// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "DpPort.h"
#include "PianoUsbcContract.h"
#include "Ucsi.h"

namespace pianodp {

inline PortEvent decodeLivePortEvent(const uint8_t *data, uint32_t length)
{
  if (!data || length != kNotifyBytes || le32At(data + 4) != 1 ||
      (le32At(data + 8) & 0xffffu) != kPanNotify) return {};
  return decodePortEvent(data, length);
}

inline bool dpWitness(const PianoUsbcDpObservation &sample, uint64_t now, int gpio, uint8_t orientation)
{
  if (!piano_usbc_observation_fresh(&sample.ucsi, now) || orientation > 1 || gpio != orientation) return false;
  const auto status = pianoucsi::decodeStatus(sample.ucsi.status, sample.ucsi.status_bytes, sample.ucsi.ucsi_version);
  return status.connected && (status.orientation < 0 || status.orientation == orientation);
}

// The port lock serializes ingest and poll. The ticket independently tests the
// atomic PAN generation and the live UCSI/GPIO witness inside AUX and LT.
class DpConnector {
 public:
  static constexpr uint64_t kPendingPanMs = 15000;

  void ingest(const PortEvent &pan, const PianoUsbcDpObservation &sample, uint64_t now)
  {
    if (pan.valid && pan.port != 0) return;
    const unsigned route = pan.valid && sample.ucsi.ready ? activeDpRoute(pan) : 0;
    if (route != route_ || pendingEpoch_ != sample.pending_epoch || (admitted_ && epoch_ != sample.epoch)) {
      invalidate();
      route_ = route;
      epoch_ = sample.epoch;
      pendingEpoch_ = sample.pending_epoch;
      minRequest_ = sample.status_request;
    }
    if (!route) return;
    const bool irq = dirty_ && latest_.irq;
    latest_ = pan;
    latest_.irq |= irq;
    panMs_ = now;
    dirty_ = true;
  }

  void poll(const PianoUsbcDpObservation &sample, uint64_t now, int gpio)
  {
    if (!route_) return;
    if (!sample.ucsi.ready || pendingEpoch_ != sample.pending_epoch || (admitted_ && epoch_ != sample.epoch) ||
        (!admitted_ && (now < panMs_ || now - panMs_ > kPendingPanMs))) {
      invalidate();
      return;
    }
    // The request itself must follow the PAN. A later commit can contain
    // MessageIn from a transaction already in flight at delivery.
    if (!admitted_ && sample.committed_status_request <= minRequest_) return;
    if (!dpWitness(sample, now, gpio, latest_.orientation)) {
      if (admitted_ || piano_usbc_observation_fresh(&sample.ucsi, now)) invalidate();
      return;
    }
    if (!dirty_) return;
    events_.submit(latest_);
    epoch_ = sample.epoch;
    admitted_ = true;
    dirty_ = false;
  }

  bool take(PortEvent &event, DpTrainingTicket &ticket, DpTrainingTicket::Witness witness)
  {
    uint32_t generation;
    if (!events_.take(event, generation)) return false;
    ticket = events_.ticket(generation);
    if (activeDpRoute(event)) {
      ticket.witness = witness;
      ticket.epoch = epoch_;
      ticket.orientation = event.orientation;
    }
    return true;
  }

  bool pending() const { return events_.pending(); }
  bool needsSample() const { return route_ != 0; }
  void invalidateIfCurrent(uint32_t generation)
  {
    if (events_.ticket(generation).current()) invalidate();
  }

 private:
  void invalidate()
  {
    if (admitted_) events_.submit(PortEvent{.valid = true});
    route_ = 0;
    admitted_ = dirty_ = false;
  }

  DpTrainingEvents events_;
  PortEvent latest_{};
  unsigned route_ = 0;
  uint64_t epoch_ = 0, pendingEpoch_ = 0, panMs_ = 0, minRequest_ = 0;
  bool admitted_ = false, dirty_ = false;
};

} // namespace pianodp
