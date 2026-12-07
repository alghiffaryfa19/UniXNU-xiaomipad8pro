// SPDX-License-Identifier: GPL-2.0-or-later
#include "DpAuxEngine.h"
#include "DpHotplug.h"

namespace pianodp {
namespace {

constexpr size_t kAuxMaxBytes = 16;
constexpr unsigned kAuxAttempts = 4, kAuxRetryUs = 400;
constexpr unsigned kAuxPollUs = 100, kAuxTimeoutUs = 250000;
constexpr uint32_t kDpcdEnd = 1u << 20;
constexpr uint8_t kDdcSegment = 0x30, kDdcEdid = 0x50;
constexpr uint8_t kWireNativeReplyMask = 0x3, kWireNativeDefer = 0x2, kWireI2cDefer = 0x8;
constexpr uint64_t kAuxIrq = kDpAhb + kAhbIntrStatus, kLinkIrq = kDpAhb + kAhbIntrStatus2;
constexpr uint64_t kMainlink = kDpLink + kLinkMainlinkCtrl, kLinkState = kDpLink + kLinkStateCtrl;

bool retryAux(DpAuxStatus status) { return status == DpAuxStatus::Defer || status == DpAuxStatus::Timeout; }

uint8_t fifoByte(uint32_t word) { return uint8_t(word >> kAuxFifoByteShift); }

} // namespace

bool DpAuxEngine::hpd(const PortEvent &event)
{
  if (level_ <= 1 || !combo_ || !event.valid || event.port != 0) return false;
  if (!event.dp || !event.hpd || event.mux == kMuxNone) return close();

  const PinInfo pin = pinInfo(event.pin);
  if (!activeDpRoute(event)) {
    close();
    return false;
  }
  if (auxOn_ && !closing_ && pin_ == event.pin && orientation_ == event.orientation) return connected();
  if (!close() || !connected() || __atomic_test_and_set(&combo_->leased_, __ATOMIC_ACQUIRE)) return false;
  owns_ = true;
  if (!combo_->begin(level_, pin, event.orientation == 1, ticket_) || !connected()) {
    close();
    return false;
  }

  savedAuxCtrl_ = io().read(kDpAux + kAuxCtrl);
  savedTimeout_ = io().read(kDpAux + kAuxTimeoutCount);
  savedLimits_ = io().read(kDpAux + kAuxLimits);
  const uint32_t auxIrq = io().read(kAuxIrq);
  if (savedAuxCtrl_ == UINT32_MAX || auxIrq == UINT32_MAX ||
      savedTimeout_ == UINT32_MAX || savedLimits_ == UINT32_MAX || !connected()) {
    close();
    return false;
  }
  savedAuxMasks_ = auxIrq & (kAuxInterrupts << kDpIrqMaskShift);
  auxOn_ = true; // Close also owns rollback of a partially programmed AUX block.
  io().write(kDpAux + kAuxTimeoutCount, 0xffff);
  io().write(kDpAux + kAuxLimits, 0xffff);
  io().write(kDpAux + kAuxCtrl, savedAuxCtrl_ | kAuxEnable);
  // Poll local status while keeping the DP source off the panel's MDSS IRQ.
  io().write(kAuxIrq, (auxIrq & kDpIrqMaskBits & ~(kAuxInterrupts << kDpIrqMaskShift)) |
                       ((auxIrq & kAuxInterrupts) << kDpIrqAckShift));
  if (io().read(kDpAux + kAuxCtrl) != (savedAuxCtrl_ | kAuxEnable) ||
      io().read(kDpAux + kAuxTimeoutCount) != 0xffff || io().read(kDpAux + kAuxLimits) != 0xffff) {
    close();
    return false;
  }
  pin_ = event.pin;
  orientation_ = event.orientation;
  return true;
}

bool DpAuxEngine::close()
{
  if (!owns_) return true;
  closing_ = true;
  if (drain_ && !drain_(drainContext_)) return false;
  if (!stopMainlink()) return false;
  if (auxOn_) {
    if (!combo_->ops_.ready(io().context, DpResource::AuxClocks)) return false;
    io().write(kDpAux + kAuxTransCtrl, 0);
    const uint32_t irq = io().read(kAuxIrq);
    if (irq == UINT32_MAX) return false;
    io().write(kAuxIrq, (irq & kDpIrqMaskBits & ~(kAuxInterrupts << kDpIrqMaskShift)) | savedAuxMasks_ |
                        ((irq & kAuxInterrupts) << kDpIrqAckShift));
    io().write(kDpAux + kAuxCtrl, savedAuxCtrl_);
    io().write(kDpAux + kAuxTimeoutCount, savedTimeout_);
    io().write(kDpAux + kAuxLimits, savedLimits_);
    const uint32_t restoredIrq = io().read(kAuxIrq);
    if (io().read(kDpAux + kAuxTransCtrl) != 0 || io().read(kDpAux + kAuxCtrl) != savedAuxCtrl_ ||
        io().read(kDpAux + kAuxTimeoutCount) != savedTimeout_ || io().read(kDpAux + kAuxLimits) != savedLimits_ ||
        restoredIrq == UINT32_MAX || (restoredIrq & (kAuxInterrupts << kDpIrqMaskShift)) != savedAuxMasks_) return false;
    auxOn_ = false;
  }
  if (!combo_->end()) return false;
  owns_ = false;
  closing_ = false;
  activeTicket_ = {};
  return true;
}

void DpAuxEngine::ackAux(uint32_t status)
{
  const uint32_t ack = (status & kAuxInterrupts) << kDpIrqAckShift;
  if (ack) io().write(kAuxIrq, (status & kDpIrqMaskBits) | ack);
}

void DpAuxEngine::clearPhyIrq()
{
  io().read(kDpAux + kAuxPhyIrqStatus);
  io().write(kDpAux + kAuxPhyIrqClear, 0x1f);
  io().write(kDpAux + kAuxPhyIrqClear, 0x9f);
  io().write(kDpAux + kAuxPhyIrqClear, 0);
}

void DpAuxEngine::resetAux()
{
  const uint32_t ctrl = io().read(kDpAux + kAuxCtrl);
  io().write(kDpAux + kAuxCtrl, ctrl | kAuxReset);
  io().delay(1000);
  io().write(kDpAux + kAuxCtrl, ctrl & ~kAuxReset);
}

DpAuxStatus DpAuxEngine::transfer(uint32_t address, const uint8_t *tx, uint8_t *rx, size_t length, uint32_t flags)
{
  if (!connected()) return DpAuxStatus::HpdLost;
  const bool i2c = flags & kAuxI2c;
  const uint8_t header[] = {uint8_t((address >> 16) | (rx ? 0x10 : 0)),
                           uint8_t(address >> 8), uint8_t(address), uint8_t(length - 1)};
  const uint32_t stale = io().read(kAuxIrq);
  if (stale == UINT32_MAX) return DpAuxStatus::IoError;
  ackAux(stale);
  for (unsigned i = 0; i < sizeof header; ++i)
    io().write(kDpAux + kAuxData, (uint32_t(header[i]) << kAuxFifoByteShift) | (i ? 0 : kAuxFifoIndexWrite));
  if (tx)
    for (size_t i = 0; i < length; ++i) io().write(kDpAux + kAuxData, uint32_t(tx[i]) << kAuxFifoByteShift);

  io().write(kDpAux + kAuxTransCtrl, 0);
  clearPhyIrq();
  if (!connected()) return DpAuxStatus::HpdLost;
  io().write(kDpAux + kAuxTransCtrl, flags | kAuxGo);

  uint32_t irq = 0;
  for (unsigned elapsed = 0;; elapsed += kAuxPollUs) {
    if (!connected()) break;
    irq = io().read(kAuxIrq);
    if ((irq & kAuxInterrupts) || elapsed == kAuxTimeoutUs) break;
    io().delay(kAuxPollUs);
  }
  // The local register reference gives AUX_STATUS's address without a field
  // layout. Keep it as a diagnostic sample; the AHB flags and RX FIFO carry
  // the documented completion and reply byte.
  lastAuxStatus_ = io().read(kDpAux + kAuxStatus);
  io().write(kDpAux + kAuxTransCtrl, flags); // Drop GO before consuming RX.

  DpAuxStatus reply;
  if (!connected()) reply = DpAuxStatus::HpdLost;
  else if (irq == UINT32_MAX || (irq & kAuxPhyError)) reply = DpAuxStatus::IoError;
  else if ((irq & kAuxWrongAddr) || (i2c && (irq & kAuxI2cNack))) reply = DpAuxStatus::Nack;
  else if (irq & kAuxWrongCount) reply = DpAuxStatus::ShortTransfer;
  else if ((irq & kAuxTimeout) || !(irq & kAuxInterrupts)) reply = DpAuxStatus::Timeout;
  else if (i2c && (irq & kAuxI2cDefer)) reply = (irq & kAuxDone) ? DpAuxStatus::Nack : DpAuxStatus::Defer;
  else if ((irq & kAuxNackDefer) || (rx && (irq & kAuxDone))) {
    io().write(kDpAux + kAuxData, kAuxFifoIndexWrite | kAuxFifoRead);
    const uint32_t first = io().read(kDpAux + kAuxData);
    if (first == UINT32_MAX) reply = DpAuxStatus::IoError;
    else if (irq & kAuxNackDefer) {
      // The controller combines these interrupts. Use the AUX reply command
      // nibble in RX's leading byte when the controller exposes a wire reply.
      const uint8_t code = fifoByte(first) >> 4;
      reply = (code & kWireNativeReplyMask) == kWireNativeDefer || (i2c && code == kWireI2cDefer)
                ? DpAuxStatus::Defer : DpAuxStatus::Nack;
    } else {
      uint8_t data[kAuxMaxBytes];
      size_t count = 0;
      for (; count < length; ++count) {
        const uint32_t word = io().read(kDpAux + kAuxData);
        if (((word >> kAuxFifoIndexShift) & 0xff) != count) break;
        data[count] = fifoByte(word);
      }
      if (!connected()) reply = DpAuxStatus::HpdLost;
      else if (count == length) {
        for (size_t i = 0; i < length; ++i) rx[i] = data[i];
        reply = DpAuxStatus::Ack;
      } else reply = DpAuxStatus::ShortTransfer;
    }
  } else reply = (irq & kAuxDone) ? DpAuxStatus::Ack : DpAuxStatus::IoError;

  if (irq != UINT32_MAX) {
    ackAux(irq);
    if (irq & kAuxPhyError) clearPhyIrq();
  }
  if (reply == DpAuxStatus::Timeout && connected()) resetAux();
  return reply;
}

DpAuxStatus DpAuxEngine::native(uint32_t address, const uint8_t *tx, uint8_t *rx, size_t length)
{
  if (!auxOn_ || closing_ || (!tx && !rx) || !length || length > kAuxMaxBytes ||
      address >= kDpcdEnd || length > kDpcdEnd - address) return DpAuxStatus::IoError;
  DpAuxStatus reply = DpAuxStatus::IoError;
  for (unsigned attempt = 0; attempt < kAuxAttempts; ++attempt) {
    if (attempt) io().delay(kAuxRetryUs);
    reply = transfer(address, tx, rx, length, 0);
    if (!retryAux(reply)) break;
  }
  return reply;
}

DpAuxStatus DpAuxEngine::auxRead(uint32_t address, uint8_t *bytes, size_t length)
{
  return native(address, nullptr, bytes, length);
}

DpAuxStatus DpAuxEngine::auxWrite(uint32_t address, const uint8_t *bytes, size_t length)
{
  return native(address, bytes, nullptr, length);
}

DpAuxStatus DpAuxEngine::readEdidBlock(unsigned block, uint8_t *bytes)
{
  const uint8_t segment = uint8_t(block / 2), start = uint8_t((block % 2) * kEdidBlockBytes);
  constexpr uint32_t mot = kAuxI2c | kAuxNoSendStop;
  DpAuxStatus reply = DpAuxStatus::Ack;
  for (unsigned attempt = 1; attempt <= kAuxAttempts; ++attempt) {
    if (segment) reply = transfer(kDdcSegment, &segment, nullptr, 1, mot);
    if (reply == DpAuxStatus::Ack) reply = transfer(kDdcEdid, &start, nullptr, 1, mot);
    for (size_t off = 0; off < kEdidBlockBytes && reply == DpAuxStatus::Ack; off += kAuxMaxBytes) {
      const bool last = off + kAuxMaxBytes == kEdidBlockBytes;
      const uint32_t flags = kAuxI2c | (off ? kAuxNoSendAddr : 0) | (last ? 0 : kAuxNoSendStop);
      reply = transfer(kDdcEdid, nullptr, bytes + off, kAuxMaxBytes, flags);
    }
    if (reply == DpAuxStatus::Ack) return reply;
    // End a possibly held DDC transaction. Replay its segment and offset on
    // retry, since a timed-out read may have advanced the sink's pointer.
    if (reply != DpAuxStatus::HpdLost) transfer(kDdcEdid, &start, nullptr, 1, kAuxI2c);
    if (attempt == kAuxAttempts || !retryAux(reply)) return reply;
    io().delay(kAuxRetryUs);
    reply = DpAuxStatus::Ack;
  }
  return reply;
}

DpEdidRead DpAuxEngine::readEdid(uint8_t *bytes, size_t capacity, size_t &length)
{
  length = 0;
  if (!bytes || capacity < kEdidBlockBytes) return DpEdidRead::InvalidBuffer;
  if (!auxOn_ || closing_) return DpEdidRead::AuxError;
  unsigned blocks = 1;
  for (unsigned block = 0; block < blocks; ++block) {
    uint8_t *data = bytes + block * kEdidBlockBytes;
    if (readEdidBlock(block, data) != DpAuxStatus::Ack) return DpEdidRead::AuxError;
    if (!edid_detail::edidChecksumOk(data)) return DpEdidRead::InvalidEdid;
    if (!block) {
      if (!edid_detail::edidHeaderOk(data) || data[126] >= kEdidMaxBlocks) return DpEdidRead::InvalidEdid;
      blocks = unsigned(data[126]) + 1;
      if (blocks * kEdidBlockBytes > capacity) return DpEdidRead::InvalidBuffer;
    }
  }
  length = blocks * kEdidBlockBytes;
  return DpEdidRead::Ok;
}

bool DpAuxEngine::configureLink(DpLink link, DpDrive drive, const DpReceiverCaps &caps)
{
  if (!connected()) return false;
  if ((link.rateKhz != link_.rateKhz || link.lanes != link_.lanes) && !stopMainlink()) return false;
  if (!combo_->setPhy(link, drive, ticket_) || !connected()) return false;
  if (mainlinkOn_) return true;

  const uint32_t config = kLinkConfigProgressiveStatic | kLinkConfigSymbolClockDiv4 | kLinkConfigRgb8 |
                          ((link.lanes - 1) << kLinkConfigLanesShift) |
                          (caps.enhancedFraming ? kLinkConfigEnhanced : 0) |
                          (caps.edpAlternateScrambler ? kLinkConfigAssr : 0);
  const uint32_t control = io().read(kMainlink);
  if (control == UINT32_MAX) return false;
  const uint32_t stopped = control & ~(kMainlinkEnable | kMainlinkReset);
  io().write(kLinkState, 0);
  io().write(kMainlink, stopped);
  io().write(kMainlink, stopped | kMainlinkReset);
  io().write(kMainlink, stopped);
  io().write(kDpLink + kLinkConfigCtrl, config);
  io().write(kDpLink + kLinkLaneMap, kLinkMap0123);
  io().write(kMainlink, stopped | kMainlinkEnable | kMainlinkFrameBoundary);
  link_ = link;
  mainlinkOn_ = true;
  return true;
}

bool DpAuxEngine::setPattern(DpTrainingPattern pattern)
{
  if (pattern != DpTrainingPattern::Disabled && !connected()) return false;
  constexpr uint32_t states[] = {0, kMainlinkTps1, kMainlinkTps2, kMainlinkTps3, kMainlinkTps4};
  const uint32_t state = states[unsigned(pattern)];
  io().write(kLinkState, 0);
  if (!state) return true;
  io().write(kLinkState, state);
  return io().waitSet(kDpLink + kLinkMainlinkReady, state << kMainlinkTrainingReadyShift, 1000, 10, ticket_);
}

struct DpAuxEngine::TrainingIo {
  DpAuxEngine &engine;
  const DpReceiverCaps &caps;

  DpAuxStatus auxRead(uint32_t addr, uint8_t *data, size_t size) { return engine.auxRead(addr, data, size); }
  DpAuxStatus auxWrite(uint32_t addr, const uint8_t *data, size_t size) { return engine.auxWrite(addr, data, size); }
  bool setPhy(uint32_t rate, unsigned lanes, unsigned swing, unsigned pre)
  {
    return engine.configureLink({rate, lanes}, {swing, pre}, caps);
  }
  bool setPattern(DpTrainingPattern pattern) { return engine.setPattern(pattern); }
  void delayUs(unsigned us) { engine.io().delay(us); }
  bool connected() const { return engine.connected(); }
};

DpTrainResult DpAuxEngine::train()
{
  DpTrainResult result{.status = DpTrainStatus::AuxError, .auxStatus = DpAuxStatus::IoError, .link = {}};
  if (!auxOn_ || closing_ || !stopMainlink()) return result;
  DpReceiverCaps caps;
  if (dp_train_detail::readReceiverCaps(*this, caps, result.auxStatus)) result = train(caps);
  else if (result.auxStatus == DpAuxStatus::Ack) result.status = DpTrainStatus::InvalidCaps;
  trained_ = result.status == DpTrainStatus::Trained;
  if (!trained_) close();
  return result;
}

DpTrainResult DpAuxEngine::train(const DpReceiverCaps &caps)
{
  TrainingIo training{*this, caps};
  return dp_train_detail::trainWithCaps(training, pinInfo(pin_).lanes, caps);
}

DpDiscoveryStatus DpAuxEngine::discover(const PortEvent &event, DpDiscovery &result)
{
  if (!hpd(event)) return DpDiscoveryStatus::RouteError;
  // After an alt-mode entry a hub may re-attach its upstream link: AUX then answers nothing for a few hundred milliseconds while
  // HPD stays high, so no new notification follows. Keep the route and re-read the receiver caps inside the retry window, as long as
  // the route's witness holds (the reference driver's window: 15 retries, 150 ms apart, for the reverse orientation).
  while (!dp_train_detail::readReceiverCaps(*this, result.caps, result.training.auxStatus)) {
    const bool wire = result.training.auxStatus != DpAuxStatus::Ack && result.training.auxStatus != DpAuxStatus::HpdLost;
    if (result.capsRetries == kSinkCapsRetries || !wire || !connected()) {
      if (result.training.auxStatus != DpAuxStatus::Ack) result.training.status = DpTrainStatus::AuxError;
      return connected() ? DpDiscoveryStatus::CapsError : DpDiscoveryStatus::HpdLost;
    }
    ++result.capsRetries;
    io().delay(kSinkCapsRetryUs);
  }
  if (!connected()) return DpDiscoveryStatus::HpdLost;
  if (result.caps.hasSinkCount()) {
    uint8_t count = 0;
    result.training.auxStatus = auxRead(kDpSinkCount, &count, 1);
    if (result.training.auxStatus != DpAuxStatus::Ack ||
        dpSinkCount(count, result.caps.revision) != 1) return DpDiscoveryStatus::TopologyError;
  }

  uint8_t bytes[kEdidMaxBytes];
  size_t length;
  result.edidRead = readEdid(bytes, sizeof bytes, length);
  if (result.edidRead != DpEdidRead::Ok) return DpDiscoveryStatus::EdidError;
  result.edidParse = parseEdid(bytes, length, result.edid);
  if (result.edidParse != EdidStatus::Ok) return DpDiscoveryStatus::EdidError;
  if (stage_ < 2) return DpDiscoveryStatus::Probed;

  result.training = train(result.caps);
  return result.training.status == DpTrainStatus::Trained ? DpDiscoveryStatus::Trained : DpDiscoveryStatus::TrainError;
}

bool DpAuxEngine::linkHealthy()
{
  uint8_t bytes[kDpHpdIrqBytes]{};
  DpHpdIrq irq;
  return auxRead(kDpSinkCount, bytes, sizeof bytes) == DpAuxStatus::Ack &&
         parseDpHpdIrq(bytes, sizeof bytes, caps_.revision, link_.lanes, irq) && irq.linkHealthy &&
         (!caps_.hasSinkCount() || (irq.sinkCount == 1 && !irq.downstreamChanged));
}

DpDiscoveryStatus DpAuxEngine::trainingEvent(unsigned flag, const PortEvent &event, const DpTrainingTicket &ticket,
                                             DpDiscovery &result)
{
  if (!dpTrainingEnabled(level_, flag) || !combo_ || !event.valid || event.port != 0) return DpDiscoveryStatus::Ignored;
  static constexpr DpDiscovery empty{};
  result = empty;
  if (!ticket.current()) return DpDiscoveryStatus::Ignored;
  if (!activeDpRoute(event)) {
    const bool hadRoute = owns_;
    result.restorePending = !close();
    if (result.restorePending) return DpDiscoveryStatus::RouteError;
    return hadRoute ? DpDiscoveryStatus::Disconnected : DpDiscoveryStatus::Ignored;
  }
  const bool repeat = attempted_ && generation_ == ticket.generation;
  if (repeat && !event.irq && trained_ && !closing_) return DpDiscoveryStatus::Ignored;
  ticket_ = &ticket;
  if (repeat && trained_ && !closing_ && linkHealthy() && connected()) {
    activeTicket_ = ticket;
    ticket_ = nullptr;
    return DpDiscoveryStatus::Ignored;
  }
  if (!close()) {
    ticket_ = nullptr;
    result.restorePending = true;
    return DpDiscoveryStatus::RouteError;
  }
  auto status = DpDiscoveryStatus::Ignored;
  if (connected() && (!repeat || event.irq)) {
    attempted_ = true;
    generation_ = ticket.generation;
    status = discover(event, result);
  }
  if (!connected()) status = DpDiscoveryStatus::HpdLost;
  ticket_ = nullptr;
  trained_ = status == DpDiscoveryStatus::Trained;
  if (trained_) {
    caps_ = result.caps;
    activeTicket_ = ticket;
  }
  else result.restorePending = closing_ || !close();
  return status;
}

bool DpAuxEngine::sendVideo()
{
  if (!trained_ || closing_ || !connected()) return false;
  io().write(kLinkState, kMainlinkSendVideo);
  videoOn_ = io().waitSet(kDpLink + kLinkMainlinkReady, kMainlinkVideoReady, 1000, 10, &activeTicket_);
  if (!videoOn_) io().write(kLinkState, 0);
  return videoOn_;
}

bool DpAuxEngine::pushIdle()
{
  if (!mainlinkOn_ || !combo_->ops_.ready(io().context, DpResource::LinkClocks)) return false;
  const uint32_t irq = io().read(kLinkIrq);
  if (irq == UINT32_MAX) return false;
  const uint32_t ack = kMainlinkIdleSent << kDpIrqAckShift;
  const uint32_t masks = irq & kDpIrqMaskBits;
  io().write(kLinkIrq, (masks & ~(kMainlinkIdleSent << kDpIrqMaskShift)) | ack);
  // A stale interrupt must not acknowledge retirement of this stream.
  const uint32_t armed = io().read(kLinkIrq);
  if (armed == UINT32_MAX || (armed & kMainlinkIdleSent)) {
    io().write(kLinkIrq, masks | ack);
    return false;
  }
  io().write(kLinkState, kMainlinkPushIdle);
  const bool idle = io().waitSet(kLinkIrq, kMainlinkIdleSent, 1000, 10);
  io().write(kLinkIrq, masks | ack);
  if (idle) videoOn_ = false;
  return idle;
}

bool DpAuxEngine::stopMainlink()
{
  if (mainlinkOn_) {
    if (!combo_->ops_.ready(io().context, DpResource::LinkClocks)) return false;
    if (videoOn_) pushIdle();
    io().write(kLinkState, 0);
    io().update(kMainlink, kMainlinkEnable, 0);
    const uint32_t control = io().read(kMainlink);
    if (control == UINT32_MAX || (control & kMainlinkEnable)) return false;
  }
  mainlinkOn_ = trained_ = videoOn_ = false;
  link_ = {};
  return true;
}

} // namespace pianodp
