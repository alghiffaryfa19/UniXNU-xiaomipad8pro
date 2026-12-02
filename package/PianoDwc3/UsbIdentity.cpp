// SPDX-License-Identifier: GPL-2.0-or-later
// The unit identity's one storage (docs/drivers/usb-device-debug.md multi-unit section). UsbDescriptors.h's derivation is pure
// and header-only; this state is not, and it cannot live there: the kernel recipe builds every TU with -fapple-kext, which gives
// an inline function's local static per-TU linkage. 6f0b5a8e's header-only `static UnitIdentity current` split the kext:
// PianoDwc3.o's copy was the only one PianoDwc3.cpp's start mutated, so the Mac saw the per-unit USB serial, while
// PianoUsbNet.o constant-folded its never-written copy into getHardwareAddress — the pad1 boot of 2026-12-02 enumerated
// "PIANO0A0B00C3" beside IOMACAddress 02:50:49:41:4e:02. One external definition here; every TU reads and writes the same bytes
// (the build gate in tooling/k27/build-native-piano-dwc3.sh refuses any object that defines the old TU-local static again).
#include "UsbDescriptors.h"

namespace pianousb {

namespace {
UnitIdentity gUnitIdentity = legacyIdentity();   // starts as the legacy identity (no piano-hw-serial in the ADT)
}

UnitIdentity &unitIdentityMutable() { return gUnitIdentity; }

bool setUnitHwSerial(const void *data, unsigned bytes)
{
  const char *s = static_cast<const char *>(data);
  while (bytes && (s[bytes - 1] == 0)) --bytes;   // the generator's string encoding: NUL-ended
  if (bytes != 8) return false;
  uint8_t decoded[4];
  for (unsigned i = 0; i < 8; ++i) {
    const char c = s[i];
    unsigned nibble;
    if (c >= '0' && c <= '9') nibble = unsigned(c - '0');
    else if (c >= 'a' && c <= 'f') nibble = unsigned(c - 'a') + 10;
    else if (c >= 'A' && c <= 'F') nibble = unsigned(c - 'A') + 10;
    else return false;
    decoded[i / 2] = uint8_t(i % 2 ? decoded[i / 2] | nibble : nibble << 4);
  }
  deriveUnitIdentity(decoded, gUnitIdentity);
  return true;
}

}  // namespace pianousb
