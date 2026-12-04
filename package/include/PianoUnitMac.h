// SPDX-License-Identifier: GPL-2.0-or-later
// PianoUnitMac.h: the unit's own address for en0 — the Wi-Fi station's and, before Wi-Fi is up, PianoNullEthernet's.
//
// Why it exists (2026-12-05, docs/drivers/wifi.md "The station's address is the unit's"): en0's address was one source constant,
// 02:50:49:41:4e:01, on every tablet. Two tablets on one access point were then one station to it: the one that ran the
// four-way handshake last held the pairwise key, the other stayed "associated" and deaf — every unicast frame for the shared
// address failed its decryption in the chip (RXDMA error 3), the group frames (one shared group key) kept arriving, and each
// re-join of one tablet ended the other's block-ack sessions and data path. An address is the unit's, never the source's.
//
// Where the address comes from, as the chip's Linux driver takes it (ath12k_mac_get_fw_mac_addr: the firmware's WMI ready event
// first, then the system firmware's device-tree address, then a made-up one) and as a Mac takes it (iBoot fills
// /chosen mac-address-wifi0):
//   1. the device tree's /chosen mac-address-wifi0 when it is a unit's address: six bytes, unicast, not zeros, and not one of
//      the retired shared constants below. The per-unit ADT build fills it with the unit's factory address (stock Android reads
//      the same one from the persist partition's wlan/wlan_mac.bin; tooling/adt/make-piano-adt.py --wifi-address-file).
//   2. else an address made from the unit's hardware serial (/chosen piano-hw-serial, the 8-hex ABL serial that PianoDwc3's
//      per-unit USB identity already uses): locally administered, 02:50:49 and 24 bits of the serial's hash.
//   3. else (no serial: the VM, an ADT older than 2026-12) the retired constant, with its source named so that the log says it.
// This chip's firmware reports an all-zero address in its ready event (stock Android's own log: "WLAN MAC address is not
// set"), so step 0 of ath12k's order never applies here; en0 is also published before the firmware runs, so the device tree's
// address is the one both interfaces can share. PianoWifi logs when a firmware ever reports an address of its own.
//
// The pure part below has no kernel dependency (host test: package/include/tests/unit_mac_host.cpp). The address itself is
// never logged whole: callers print the source and at most the first three bytes.
#pragma once
#include <stddef.h>
#include <stdint.h>

namespace pianounitmac {

// The shared constants of piano's own prefix, all retired as unit addresses: PianoNullEthernet's and the station's old en0
// (4e:01), the legacy USB network pair (4e:02, 4e:03) and the station's old second-interface address (4e:04). The same set as
// PianoDwc3's kFixedMacs (UsbDescriptors.h).
constexpr uint8_t kSharedPrefix[5] = {0x02, 0x50, 0x49, 0x41, 0x4e};
constexpr uint8_t kLegacyEn0[6] = {0x02, 0x50, 0x49, 0x41, 0x4e, 0x01};

enum Source : uint8_t {
  kSourceSystemFirmware = 1,   // /chosen mac-address-wifi0 carried a unit's address
  kSourceSerial = 2,           // made from /chosen piano-hw-serial
  kSourceLegacy = 3,           // neither: the retired shared constant (no unit identity in this device tree)
};

struct Result {
  uint8_t mac[6];
  Source source;
};

// An address a station can take: unicast and not all zeros (all ones is a group address already).
inline bool usable(const uint8_t *m)
{
  if (!m || (m[0] & 1)) return false;
  uint8_t any = 0;
  for (unsigned i = 0; i < 6; ++i) any |= m[i];
  return any != 0;
}

inline bool sharedConstant(const uint8_t *m)
{
  if (!m) return false;
  for (unsigned i = 0; i < 5; ++i)
    if (m[i] != kSharedPrefix[i]) return false;
  return m[5] >= 0x01 && m[5] <= 0x04;
}

// The device tree's property as a unit's address: exactly six bytes, usable, and not a retired shared constant.
inline bool unitAddress(const void *bytes, size_t length)
{
  const uint8_t *m = static_cast<const uint8_t *>(bytes);
  return m && length == 6 && usable(m) && !sharedConstant(m);
}

// The address made from the hardware serial: the property is the generator's string ("0c0d0093" and a NUL), eight hex digits
// in either case. 32-bit FNV-1a over the eight lowercase digits, folded to 24 bits, behind 02:50:49. The fourth byte is never
// 0x41: 02:50:49:41 is the space of the retired constants and of PianoDwc3's per-unit USB addresses (UsbDescriptors.h), and an
// en0 on a network must not equal a USB cable's end of another unit.
inline bool fromSerial(const void *data, size_t bytes, uint8_t out[6])
{
  const char *s = static_cast<const char *>(data);
  if (!s || !out) return false;
  while (bytes && s[bytes - 1] == 0) --bytes;
  if (bytes != 8) return false;
  uint32_t h = 2166136261u;
  for (unsigned i = 0; i < 8; ++i) {
    char c = s[i];
    if (c >= 'A' && c <= 'F') c = char(c - 'A' + 'a');
    if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false;
    h = (h ^ uint8_t(c)) * 16777619u;
  }
  const uint32_t folded = (h ^ (h >> 24)) & 0xffffffu;
  out[0] = 0x02;
  out[1] = 0x50;
  out[2] = 0x49;
  out[3] = uint8_t(folded >> 16);
  out[4] = uint8_t(folded >> 8);
  out[5] = uint8_t(folded);
  if (out[3] == 0x41) out[3] = 0xc1;
  return true;
}

inline Result resolve(const void *treeMac, size_t treeMacBytes, const void *serial, size_t serialBytes)
{
  Result r{};
  if (unitAddress(treeMac, treeMacBytes)) {
    const uint8_t *m = static_cast<const uint8_t *>(treeMac);
    for (unsigned i = 0; i < 6; ++i) r.mac[i] = m[i];
    r.source = kSourceSystemFirmware;
  } else if (fromSerial(serial, serialBytes, r.mac)) {
    r.source = kSourceSerial;
  } else {
    for (unsigned i = 0; i < 6; ++i) r.mac[i] = kLegacyEn0[i];
    r.source = kSourceLegacy;
  }
  return r;
}

inline const char *sourceName(Source source)
{
  switch (source) {
    case kSourceSystemFirmware: return "the unit's address in the device tree (/chosen mac-address-wifi0)";
    case kSourceSerial: return "an address made from the unit's hardware serial (the device tree carries no unit address)";
    case kSourceLegacy: break;
  }
  return "the retired shared constant (this device tree has neither a unit address nor a hardware serial: two such units must "
         "never join one network)";
}

}  // namespace pianounitmac

#if defined(KERNEL) && defined(__cplusplus)
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IORegistryEntry.h>
#include <libkern/c++/OSData.h>

// The unit's en0 address from the booted device tree. Called at a driver's start (no lock needed: /chosen is static).
inline pianounitmac::Result pianoUnitMacFromDeviceTree()
{
  IORegistryEntry *chosen = IORegistryEntry::fromPath("/chosen", gIODTPlane);
  OSData *mac = chosen ? OSDynamicCast(OSData, chosen->getProperty("mac-address-wifi0")) : nullptr;
  OSData *serial = chosen ? OSDynamicCast(OSData, chosen->getProperty("piano-hw-serial")) : nullptr;
  const pianounitmac::Result r =
      pianounitmac::resolve(mac ? mac->getBytesNoCopy() : nullptr, mac ? mac->getLength() : 0,
                            serial ? serial->getBytesNoCopy() : nullptr, serial ? serial->getLength() : 0);
  if (chosen) chosen->release();
  return r;
}
#endif
