// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include "ChargePump.h"
#include "Gauge.h"

namespace pianopower {

// The service worker owns both this transaction and the forward CP driver.
// Only a claimed transaction may write these SC8541 fields.
class ReverseVbus {
 public:
  enum class State : uint8_t { idle, waiting, enabled, isolated, held };
  static constexpr uint8_t kGate = 0x40, kManual = 0x40, kOvpGate = 0x20, kReverseMode = 0x41;
  static constexpr uint8_t kGateMask = kManual | kOvpGate;
  static constexpr uint8_t kCpMode = PIANO_CP_CHG_EN | PIANO_CP_EN_BYPASS;

  struct Inputs {
    bool request, route, on, settled, forward, penOff, boost, gate, fault, cleanup;
  };

  State state() const { return state_; }
  bool ownsHardware() const { return owned_; }
  bool safeForSleep() const { return !owned_ || state_ == State::isolated; }
  bool permits() const { return state_ == State::enabled && verified_; }
  bool blocksSink() const { return owned_ || state_ == State::waiting; }

  void newRequest()
  {
    if (owned_) return;
    state_ = State::idle;
    refused_ = verified_ = false;
  }

  void step(I2cBus &bus, const Inputs &in)
  {
    const bool lostGate = verified_ && !in.gate;
    verified_ = false;
    if (owned_ && (state_ != State::enabled || !in.request || !in.route || !in.on ||
                   !in.settled || in.forward || !in.penOff || !in.boost || lostGate || in.fault || in.cleanup)) {
      isolate(bus, in.cleanup);
      return;
    }
    if (owned_) {
      if (!readMode(bus, kGateMask)) {
        isolate(bus, in.cleanup);
        return;
      }
      verified_ = in.gate;
      return;
    }
    if (!in.request) {
      state_ = State::idle;
      refused_ = false;
      return;
    }
    state_ = State::waiting;
    if (refused_ || !in.route || !in.on || !in.settled || in.forward || !in.penOff || !in.boost ||
        in.fault || in.cleanup || !readMode(bus, 0)) return;
    owned_ = true;    // retain ownership across partial writes and uncertain cleanup
    if (update(bus, kGate, kManual, kManual) && update(bus, kGate, kGateMask, kGateMask) && readMode(bus, kGateMask)) {
      state_ = State::enabled;
      verified_ = in.gate;
    } else {
      isolate(bus, in.cleanup);
    }
  }

 private:
  static bool read(I2cBus &bus, uint8_t reg, uint8_t &value)
  {
    return bus.readRegisterByte(PIANO_CP_ADDRESS, reg, &value) == I2cResult::ok;
  }

  static bool check(I2cBus &bus, uint8_t reg, uint8_t mask, uint8_t value)
  {
    uint8_t v = 0;
    return read(bus, reg, v) && (v & mask) == value;
  }

  static bool update(I2cBus &bus, uint8_t reg, uint8_t mask, uint8_t value)
  {
    uint8_t v = 0;
    if (!read(bus, reg, v)) return false;
    if ((v & mask) != value &&
        bus.writeRegisterByte(PIANO_CP_ADDRESS, reg, uint8_t((v & ~mask) | value)) != I2cResult::ok) return false;
    return check(bus, reg, mask, value);
  }

  static bool readMode(I2cBus &bus, uint8_t gate)
  {
    if (!check(bus, PIANO_CP_REG_DEVICE, 0xff, PIANO_CP_DEVICE_ID) ||
        !check(bus, PIANO_CP_REG_CTRL2, kCpMode, 0) || !check(bus, kGate, kGateMask, gate)) return false;
    for (unsigned i = 0; i < sizeof kCpProtectionMask; ++i) {
      if (!check(bus, uint8_t(PIANO_CP_REG_STAT_FIRST + i), kCpProtectionMask[i], 0) ||
          !check(bus, uint8_t(PIANO_CP_REG_STAT_FIRST + i + sizeof kCpProtectionMask), kCpProtectionMask[i], 0)) return false;
    }
    return true;
  }

  void isolate(I2cBus &bus, bool detached)
  {
    refused_ = true;
    // Keep the gate forced off while the firmware may still be sourcing.
    // Restore automatic gate control only after independent physical detach.
    bool safe = update(bus, kGate, kGateMask, kManual);
    safe = update(bus, PIANO_CP_REG_CTRL2, kCpMode, 0) && safe;
    safe = update(bus, PIANO_CP_REG_REVERSE, 0x84, 0) && safe;
    safe = update(bus, kReverseMode, 0x90, 0) && safe;
    if (safe && detached) {
      safe = update(bus, kGate, kGateMask, 0);
      if (!safe) update(bus, kGate, kGateMask, kManual);
    }
    state_ = safe ? State::isolated : State::held;
    owned_ = !safe || !detached;
  }

  State state_ = State::idle;
  bool owned_ = false, verified_ = false, refused_ = false;
};

} // namespace pianopower
