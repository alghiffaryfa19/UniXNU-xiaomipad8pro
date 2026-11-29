// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <stdint.h>

// One lease word per physical PHY (the USB-C connector arbiter's, PianoUsbcArbiter.h). USB3 can publish an already initialized
// route or withdraw it only when DP has no claim. DP4 excludes USB3. DP2 pins an existing, same-orientation USB3 route for the entire
// DP lease. USB2HOST (bit 8) is the USB2 host loan on UTMI-as-PIPE: it locks the QSCRATCH PIPE selection at UTMI, coexists with DP4 and
// DP2 (it never touches the QMP or the DIO4485) and excludes a USB3 route (a SuperSpeed PIPE). Each holder changes only its own bits.
class PianoUsbComboLease {
 public:
  static constexpr uint32_t kUsb3Mask = 3, kDp = 4, kUsb2Host = 8;

  bool claimUsb3(bool flipped) { return update(kUsb3Mask | kDp | kUsb2Host, 0, usb(flipped)); }
  bool releaseUsb3(bool flipped) { return update(kUsb3Mask | kDp, usb(flipped), 0, usb(flipped)); }

  bool claimDp(bool shareUsb3, bool flipped)
  {
    // DP4: no USB3 route and no DP. DP2 sharing: exactly this orientation's USB3 route and no DP.
    return update(kUsb3Mask | kDp, shareUsb3 ? usb(flipped) : 0, kDp);
  }

  bool borrowUsb3ForDp(bool flipped) { return update(kUsb3Mask | kDp | kUsb2Host, 0, usb(flipped) | kDp); }
  void releaseDp(bool returnBorrowedUsb3 = false)
  {
    __atomic_fetch_and(&state_, returnBorrowedUsb3 ? ~(kUsb3Mask | kDp) : ~kDp, __ATOMIC_RELEASE);
  }

  // The USB2 host's bit: refused while a USB3 route exists or another loan holds it.
  bool claimUsb2Host() { return update(kUsb3Mask | kUsb2Host, 0, kUsb2Host); }
  void releaseUsb2Host() { __atomic_fetch_and(&state_, ~kUsb2Host, __ATOMIC_RELEASE); }
  bool usb2HostHeld() const { return word() & kUsb2Host; }
  uint32_t word() const { return __atomic_load_n(&state_, __ATOMIC_ACQUIRE); }

 private:
  static constexpr uint32_t usb(bool flipped) { return flipped ? 2 : 1; }
  // Compare the bits in mask with expected; on a match set the bits in add (and clear those in remove). Bits outside mask are kept.
  bool update(uint32_t mask, uint32_t expected, uint32_t add, uint32_t remove = 0)
  {
    uint32_t now = __atomic_load_n(&state_, __ATOMIC_ACQUIRE);
    for (;;) {
      if ((now & mask) != expected) return false;
      const uint32_t want = (now & ~remove) | add;
      if (__atomic_compare_exchange_n(&state_, &now, want, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return true;
    }
  }

  uint32_t state_ = 0;
};

// Defined by PianoPower, with one boot-lifetime instance for the board port.
// The owner retains its USB3 claim while the firmware/driver owns QMP.
extern "C" PianoUsbComboLease piano_usbc_combo_lease;
