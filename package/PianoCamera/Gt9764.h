// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "CciMaster.h"
#include "PianoCameraABI.h"

namespace pianocamera {

class Gt9764 {
 public:
  static constexpr unsigned kParkLimitUs = 750000;

  uint32_t state = kPianoCameraFocusOff;
  uint32_t position = kPianoCameraFocusUnknown;

  void begin(bool powered) { state = powered ? kPianoCameraFocusInitializing : kPianoCameraFocusUnavailable; }
  bool canRequest() const
  {
    return !pending_ && (state == kPianoCameraFocusReady || state == kPianoCameraFocusMoving || state == kPianoCameraFocusScanning);
  }
  bool scanning() const { return state == kPianoCameraFocusScanning; }
  bool failed() const { return state == kPianoCameraFocusFailed; }

  void request(uint32_t command)
  {
    if (!canRequest() || command > kPianoCameraFocusScan) return;
    if (command == kPianoCameraFocusScan) {
      state = kPianoCameraFocusScanning;
      original_ = position <= kPianoCameraFocusMax ? position : 0;
      best_ = original_;
      bestScore_ = 0;
      scanStep_ = kCoarse;
      scanEnd_ = kPianoCameraFocusMax;
      target_ = 0;
    } else {
      state = kPianoCameraFocusMoving;
      target_ = command;
    }
  }

  bool needsScore(uint64_t now, unsigned frame) const { return scanning() && settled(now, frame); }
  void score(uint32_t contrast)
  {
    if (contrast > bestScore_ || (contrast == bestScore_ && distance(position, original_) < distance(best_, original_))) {
      best_ = position;
      bestScore_ = contrast;
    }
    if (position < scanEnd_) {
      const unsigned next = position + scanStep_;
      target_ = next < scanEnd_ ? next : scanEnd_;
    } else if (scanStep_ == kCoarse) {
      scanStep_ = 32;
      target_ = best_ > kCoarse ? best_ - kCoarse : 0;
      scanEnd_ = best_ + kCoarse < kPianoCameraFocusMax ? best_ + kCoarse : unsigned(kPianoCameraFocusMax);
    } else {
      state = kPianoCameraFocusMoving;
      target_ = best_;
    }
  }

  // A caller can stop the sweep at any point. Drain a submitted transfer and
  // park from the last acknowledged code in steps of at most 16.
  void stop(bool park) { stopping_ = true; park_ = park; }
  bool stopped() const { return stopped_; }

  template<class Bus>
  void service(Bus &bus, uint64_t now, unsigned frame)
  {
    if (pending_) {
      const CciResult result = bus.focusPoll(now);
      if (result == CciResult::pending) return;
      const Write completed = pending_;
      pending_ = Write::none;
      if (result != CciResult::ok) {
        state = kPianoCameraFocusFailed;
        position = kPianoCameraFocusUnknown;
        positionUncertain_ = completed != Write::init;
        return;
      }
      if (completed == Write::init) {
        ++init_;
        nextUs_ = now + (init_ > 1 ? 100 : 0);
      } else {
        position = submitted_;
        nextUs_ = now + (completed == Write::moveDac ? 20000 : 7000);
        settledFrame_ = frame + 3;
        if (completed == Write::initDac) ++init_;
      }
      return;
    }
    if (stopping_) {
      if (park_ && positionUncertain_ && !readbackUsed_) {
        // A timeout can follow a DAC write that the lens already accepted.
        // Read its actual code once before choosing any further park step.
        readbackUsed_ = true;
        positionUncertain_ = false;
        if (bus.focusReadPosition(position)) nextUs_ = now + 7000;
      }
      if (!park_ || position == kPianoCameraFocusUnknown) stopped_ = true;
      else if (now >= nextUs_) {
        if (position == 0) stopped_ = true;
        else move(bus, now, position > 16 ? position - 16 : 0, Write::park);
      }
      return;
    }
    if (state == kPianoCameraFocusInitializing && now >= nextUs_) {
      constexpr uint8_t init[][2] = {{0x02, 0x00}, {0x02, 0x02}, {0x06, 0x40}, {0x07, 0x73}};
      constexpr unsigned settings = sizeof init / sizeof init[0];
      if (init_ < settings) submit(bus, now, init[init_], 2, Write::init);
      else if (init_ == settings) move(bus, now, 0, Write::initDac);
      else state = kPianoCameraFocusReady;
    } else if (state == kPianoCameraFocusMoving || scanning()) {
      if (target_ != position) move(bus, now, target_, Write::moveDac);
      else if (!scanning() && settled(now, frame)) state = kPianoCameraFocusReady;
    }
  }

 private:
  enum Write : uint8_t { none, init, initDac, moveDac, park };
  static constexpr unsigned kCoarse = 128;
  static unsigned distance(unsigned a, unsigned b) { return a > b ? a - b : b - a; }
  Write pending_ = Write::none;
  bool stopping_ = false, park_ = false, stopped_ = false;
  bool positionUncertain_ = false, readbackUsed_ = false;
  unsigned init_ = 0, settledFrame_ = 0;
  uint64_t nextUs_ = 0;
  uint32_t target_ = 0, submitted_ = 0, original_ = 0, best_ = 0, bestScore_ = 0;
  unsigned scanStep_ = 0, scanEnd_ = 0;

  bool settled(uint64_t now, unsigned frame) const
  {
    return !pending_ && position == target_ && now >= nextUs_ && frame >= settledFrame_;
  }
  template<class Bus>
  void submit(Bus &bus, uint64_t now, const uint8_t *data, unsigned count, Write kind)
  {
    if (bus.focusWrite(data, count, now) == CciResult::pending) pending_ = kind;
    else {
      state = kPianoCameraFocusFailed;
      position = kPianoCameraFocusUnknown;
    }
  }
  template<class Bus>
  void move(Bus &bus, uint64_t now, uint32_t dac, Write kind)
  {
    const uint8_t data[] = {0x03, uint8_t(dac >> 8), uint8_t(dac)};
    submitted_ = dac;
    submit(bus, now, data, sizeof data, kind);
  }
};

// Squared same-colour gradients reject flat areas and ignore clipped or
// near-black pairs. The caller only passes green sites in the rear RAW10 ROI.
inline uint32_t focusGradient(uint32_t a, uint32_t b)
{
  if (a < kRawBlack + 8 || b < kRawBlack + 8 || a >= kRawSaturated || b >= kRawSaturated) return 0;
  const unsigned delta = a > b ? a - b : b - a;
  return delta > 4 ? (delta - 4) * (delta - 4) : 0;
}

}  // namespace pianocamera
