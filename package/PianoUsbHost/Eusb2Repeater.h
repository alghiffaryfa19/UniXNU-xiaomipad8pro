// SPDX-License-Identifier: GPL-2.0-or-later
// Host clock forcing uses only the two force bits documented in UsbHostHw.h.
#pragma once
#include "UsbHostHw.h"

namespace pianousbhost {

// Bus supplies bool read(uint8_t reg, uint8_t &value) and bool write(uint8_t reg, uint8_t value).
// A failed write can still have reached the device. Keep the original bits until
// readback confirms recovery, and leave unrelated bits as found on each restore.
class Eusb2Repeater {
 public:
  bool pending() const { return restoreEnable_ || restoreValue_; }

  template <class Bus> bool enter(bool enabled, Bus &bus)
  {
    if (!enabled) return true;
    if (pending() || !bus.read(kRepForceEn5, savedEnable_) || !bus.read(kRepForceVal5, savedValue_)) return false;

    // Set the value before enabling the override.
    restoreValue_ = true;
    if (setBit(bus, kRepForceVal5, savedValue_, kRepForce19p2)) {
      restoreEnable_ = true;
      if (setBit(bus, kRepForceEn5, savedEnable_, kRepForce19p2)) return true;
    }
    restore(bus);
    return false;
  }

  template <class Bus> bool restore(Bus &bus)
  {
    if (restoreEnable_) {
      if (!restoreBit(bus, kRepForceEn5, savedEnable_)) return false;
      restoreEnable_ = false;
    }
    if (restoreValue_) {
      if (!restoreBit(bus, kRepForceVal5, savedValue_)) return false;
      restoreValue_ = false;
    }
    return true;
  }

 private:
  template <class Bus> static bool setBit(Bus &bus, uint8_t reg, uint8_t before, uint8_t bit)
  {
    const uint8_t after = uint8_t((before & ~kRepForce19p2) | (bit & kRepForce19p2));
    if (after == before) return true;
    uint8_t actual = 0;
    return bus.write(reg, after) && bus.read(reg, actual) && ((actual ^ after) & kRepForce19p2) == 0;
  }

  template <class Bus> static bool restoreBit(Bus &bus, uint8_t reg, uint8_t saved)
  {
    uint8_t current = 0;
    return bus.read(reg, current) && setBit(bus, reg, current, saved);
  }

  uint8_t savedEnable_ = 0, savedValue_ = 0;
  bool restoreEnable_ = false, restoreValue_ = false;
};

} // namespace pianousbhost
