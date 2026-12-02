// SPDX-License-Identifier: GPL-2.0-or-later
// The descriptors of the piano debug gadget: a composite device (IAD) with kPorts CDC-ACM functions and, with
// piano-usb-net=1, a CDC-NCM network function after them; USB 2.0 high/full speed. Port 0 is the kernel console and monitor,
// port 1 the user pipe (/dev/pianousb). Layout from the USB 2.0 spec (chapter 9), the USB IAD ECN, CDC 1.2 / PSTN 1.2 (ACM),
// CDC ECM 1.2 (the Ethernet networking functional descriptor) and CDC NCM 1.0; no other source. Portable: built for the kernel
// and for the host tests (tests/usb_gadget_host.cpp, tests/ncm_host.cpp).
#pragma once
#include <stdint.h>
#include <stddef.h>

namespace pianousb {

// At most three ports: 0 kernel console, 1 user pipe, 2 input (only with piano-usb-hid=1; without it the device has two, exactly
// as before the input port existed).
constexpr unsigned kPorts = 3, kPortConsole = 0, kPortPipe = 1, kPortInput = 2;
// pid.codes test VID/PID (1209:0001, "for private testing"); piano-usb-pid=<n> overrides the PID.
constexpr uint16_t kVendor = 0x1209, kProduct = 0x0001, kRelease = 0x0100;
// The constexpr strings are the legacy identity (no unit serial; docs/drivers/README.md privacy rule): a unit's own serial arrives
// as ADT /chosen piano-hw-serial (make-piano-adt.py --hw-serial) and replaces strings 3 and 8 at runtime (setUnitHwSerial, below).
// Port p's functions are named by string 4 + p. Strings 7 and 8 exist only with the network function (the ACM-only device has
// exactly the strings it always had): its name and the MAC address of the Mac's end of the link (iMACAddress: 12 hex digits, the
// first the high nibble of the first byte).
constexpr const char *kStrings[] = {nullptr, "UniXNU", "piano macOS debug", "PIANODBG", "piano kernel console", "piano user pipe",
                                    "piano input", "piano network", "025049414E03"};
constexpr unsigned kStringCount = sizeof kStrings / sizeof kStrings[0], kStringCountAcm = 7;
constexpr unsigned kStrSerial = 3;
constexpr uint8_t kStrNet = 7, kStrNetMac = 8;
// The legacy NCM MACs (locally administered, "PIAN" as PianoNullEthernet's en0 02:50:49:41:4e:01, no unit serial in the ADT):
// the tablet's interface (PianoUsbNet) and the Mac's end (the NCM function's iMACAddress, also GET_NET_ADDRESS).
constexpr uint8_t kNetDeviceMac[6] = {0x02, 0x50, 0x49, 0x41, 0x4e, 0x02}, kNetHostMac[6] = {0x02, 0x50, 0x49, 0x41, 0x4e, 0x03};
// The OUI's fixed identities the derivation must never produce and the Mac-side interface scans (piano-usbnet-address.sh,
// desk-ssh.sh) must never treat as USB cables: PianoNullEthernet's en0 4e:01, the legacy USB pair 4e:02/4e:03 (above) and the
// Wi-Fi station 4e:04 (PianoWifi's kLocalMac, WifiHw.h). One reserved set, shared byte for byte with those two shell copies.
constexpr uint8_t kFixedMacs[4][6] = {{0x02, 0x50, 0x49, 0x41, 0x4e, 0x01}, {0x02, 0x50, 0x49, 0x41, 0x4e, 0x02},
                                      {0x02, 0x50, 0x49, 0x41, 0x4e, 0x03}, {0x02, 0x50, 0x49, 0x41, 0x4e, 0x04}};

// The per-unit identity of one tablet (docs/drivers/usb-device-debug.md multi-unit section): everything the gadget shows two
// plugged-in tablets differently, derived from the 8-hex ABL fastboot serial (ADT /chosen piano-hw-serial, bytes b0 b1 b2 b3).
// Without it every field is the legacy constant above (the VM, an older ADT: byte for byte what the gadget always showed).
struct UnitIdentity {
  char serial[14];        // iSerialNumber: "PIANODBG" or "PIANO" + the serial uppercased ("PIANO0A0B00C3"), NUL-ended
  uint8_t netDeviceMac[6];   // the tablet's end (PianoUsbNet): 02:50:49:41:<b2>:<b3 & 0xfe>
  uint8_t netHostMac[6];     // the Mac's end (iMACAddress string 8 and GET_NET_ADDRESS): 02:50:49:41:<b2>:<b3 | 0x01>
  char netMacHex[13];     // iMACAddress: the 12 uppercase hex digits of netHostMac
};

// One pure derivation, one shared contract: the same table in the kernel (here),
// tooling/native/piano-usbnet-address/piano-usbnet-address.sh, tooling/native/desk-ssh.sh and the host tests
// (tests/usb_gadget_host.cpp) — identical escape rule and identical reserved/fixed MAC set kFixedMacs in all of them; the
// shells derive addresses from a MAC, this derives the identity from the serial bytes.
// The escape: a serial whose pair would come out as ANY fixed identity of this OUI (b2 = 0x4e with (b3 & 0xfe) in {0x00: the Mac's
// end is PianoNullEthernet's 4e:01, 0x02: the legacy USB pair, 0x04: the tablet's end is the Wi-Fi station's 4e:04}) flips b2's
// top bit instead, so a derived identity never equals a fixed MAC and a plugged-in unit never enumerates with the shared identity
// another unit without the property shows.
constexpr UnitIdentity legacyIdentity()
{
  UnitIdentity u{};
  u.serial[0] = 'P'; u.serial[1] = 'I'; u.serial[2] = 'A'; u.serial[3] = 'N'; u.serial[4] = 'O'; u.serial[5] = 'D'; u.serial[6] = 'B';
  u.serial[7] = 'G';
  for (unsigned i = 0; i < 6; ++i) { u.netDeviceMac[i] = kNetDeviceMac[i]; u.netHostMac[i] = kNetHostMac[i]; }
  const char *hex = "025049414E03";
  for (unsigned i = 0; i < 12; ++i) u.netMacHex[i] = hex[i];
  return u;
}

inline void deriveUnitIdentity(const uint8_t serialBytes[4], UnitIdentity &out)
{
  out = legacyIdentity();
  static const char hex[] = "0123456789ABCDEF";
  out.serial[0] = 'P'; out.serial[1] = 'I'; out.serial[2] = 'A'; out.serial[3] = 'N'; out.serial[4] = 'O';
  for (unsigned i = 0; i < 4; ++i) { out.serial[5 + 2 * i] = hex[serialBytes[i] >> 4]; out.serial[6 + 2 * i] = hex[serialBytes[i] & 0xf]; }
  uint8_t b2 = serialBytes[2], b3 = serialBytes[3];
  // The escape (the shared contract above): b2 = 0x4e and the tablet's end b3 & 0xfe one of {0x00 (the Mac's end would be the
  // reserved 4e:01), 0x02 (the legacy pair), 0x04 (the tablet's end would be the Wi-Fi's reserved 4e:04)} flips b2's top bit.
  // The Mac's end is always odd and the tablet's always even, so these three cover every way a derivation could hit kFixedMacs.
  const uint8_t pair = uint8_t(b3 & 0xfe);
  if (b2 == kNetDeviceMac[4] && (pair == 0x00 || pair == kNetDeviceMac[5] || pair == 0x04)) b2 = uint8_t(b2 ^ 0x80);
  out.netDeviceMac[4] = b2; out.netDeviceMac[5] = uint8_t(b3 & 0xfe);
  out.netHostMac[4] = b2; out.netHostMac[5] = uint8_t(b3 | 0x01);
  for (unsigned i = 0; i < 6; ++i) {
    out.netMacHex[2 * i] = hex[out.netHostMac[i] >> 4];
    out.netMacHex[2 * i + 1] = hex[out.netHostMac[i] & 0xf];
  }
}

// The identity in force. PianoDwc3 sets it once at start from the ADT, before the gadget binds and before PianoUsbNet publishes
// its interface. NOT a header-only static: the kernel recipe's -fapple-kext makes an inline function's static TU-local, so
// PianoDwc3.o and PianoUsbNet.o would each hold (or fold) their own copy — the identity's storage is UsbIdentity.cpp's, one
// external definition every TU shares (build-native-piano-dwc3.sh gates it).
UnitIdentity &unitIdentityMutable();
inline const UnitIdentity &unitIdentity() { return unitIdentityMutable(); }

// From the ADT property's bytes (the 8 hex characters, optional trailing NULs): false when they are not a serial, and the legacy
// identity stays. The only writer of the identity (PianoDwc3.cpp's start; UsbIdentity.cpp's definition).
bool setUnitHwSerial(const void *data, unsigned bytes);

// Logical endpoints of port p: notification IN (1 + 2p), bulk IN/OUT (2 + 2p).
constexpr uint8_t notifyEp(unsigned p) { return uint8_t(1 + 2 * p); }
constexpr uint8_t bulkEp(unsigned p) { return uint8_t(2 + 2 * p); }
// DWC3 physical endpoint: 2 * number + direction (1 = IN)
constexpr unsigned physOf(uint8_t ep, bool in) { return ep * 2u + (in ? 1u : 0u); }
constexpr uint16_t kNotifyMps = 16;
constexpr uint8_t kNotifyIntervalHs = 9, kNotifyIntervalFs = 32;   // 2^(9-1) x 125 us = 32 ms; 32 ms
// The network function (piano-usb-net=1) takes the endpoints of a fourth port whatever the port count: notification IN 7, bulk
// IN/OUT 8. Its interfaces follow the ports' (2 ports: 4 and 5; 3 ports: 6 and 7), so every port keeps its interface numbers.
constexpr unsigned kNetSlot = kPorts;
constexpr uint8_t kNetNotifyEp = notifyEp(kNetSlot), kNetBulkEp = bulkEp(kNetSlot);
constexpr uint16_t kNetMaxSegment = 1514;    // an Ethernet frame without its FCS
constexpr unsigned kNetFunctionBytes = 85;   // the network function's descriptors, IAD to the last bulk endpoint

struct DescWriter {
  uint8_t *out;
  unsigned cap, len;
  void b(uint8_t v) { if (len < cap) out[len] = v; ++len; }
  void w(uint16_t v) { b(uint8_t(v)); b(uint8_t(v >> 8)); }
};

inline unsigned deviceDescriptor(uint8_t *out, unsigned cap, uint16_t product)
{
  DescWriter d{out, cap, 0};
  d.b(18); d.b(1); d.w(0x0200);
  d.b(0xef); d.b(0x02); d.b(0x01);           // miscellaneous / common class / interface association
  d.b(64);
  d.w(kVendor); d.w(product); d.w(kRelease);
  d.b(1); d.b(2); d.b(3); d.b(1);
  return d.len;
}

inline unsigned qualifierDescriptor(uint8_t *out, unsigned cap)
{
  DescWriter d{out, cap, 0};
  d.b(10); d.b(6); d.w(0x0200); d.b(0xef); d.b(0x02); d.b(0x01); d.b(64); d.b(1); d.b(0);
  return d.len;
}

// type 2 (configuration) or 7 (other speed configuration); highSpeed selects the packet sizes of the bulk endpoints;
// ports (1..kPorts) the number of ACM functions (1 when the core has too few IN endpoints, see PianoDwc3.cpp); net adds the
// CDC-NCM function after them (without it the descriptor is byte for byte the ACM-only one).
inline unsigned configDescriptor(uint8_t *out, unsigned cap, uint8_t type, bool highSpeed, unsigned ports = kPorts, bool net = false)
{
  const uint16_t mps = highSpeed ? 512 : 64;
  DescWriter d{out, cap, 0};
  d.b(9); d.b(type); d.w(0);                 // total length patched below
  d.b(uint8_t(2 * ports + (net ? 2 : 0))); d.b(1); d.b(0); d.b(0xc0); d.b(50);   // self powered, 100 mA
  for (unsigned p = 0; p < ports; ++p) {
    const uint8_t comm = uint8_t(2 * p), data = uint8_t(2 * p + 1), name = uint8_t(4 + p);
    d.b(8); d.b(0x0b); d.b(comm); d.b(2); d.b(0x02); d.b(0x02); d.b(0x01); d.b(name);          // IAD
    d.b(9); d.b(4); d.b(comm); d.b(0); d.b(1); d.b(0x02); d.b(0x02); d.b(0x01); d.b(name);     // communications interface (ACM)
    d.b(5); d.b(0x24); d.b(0x00); d.w(0x0110);                                                 // header
    d.b(5); d.b(0x24); d.b(0x01); d.b(0x00); d.b(data);                                        // call management
    d.b(4); d.b(0x24); d.b(0x02); d.b(0x02);                                                   // ACM: line coding + serial state
    d.b(5); d.b(0x24); d.b(0x06); d.b(comm); d.b(data);                                        // union
    d.b(7); d.b(5); d.b(uint8_t(0x80 | notifyEp(p))); d.b(0x03); d.w(kNotifyMps);
    d.b(highSpeed ? kNotifyIntervalHs : kNotifyIntervalFs);
    d.b(9); d.b(4); d.b(data); d.b(0); d.b(2); d.b(0x0a); d.b(0x00); d.b(0x00); d.b(name);     // data interface (named too: the
                                                                                               // Mac's serial node hangs below it)
    d.b(7); d.b(5); d.b(bulkEp(p)); d.b(0x02); d.w(mps); d.b(0);                               // bulk OUT
    d.b(7); d.b(5); d.b(uint8_t(0x80 | bulkEp(p))); d.b(0x02); d.w(mps); d.b(0);               // bulk IN
  }
  if (net) {   // CDC-NCM 1.0: a communications interface (notifications) and a data interface whose alternate 1 has the bulk pair
    const uint8_t comm = uint8_t(2 * ports), data = uint8_t(2 * ports + 1);
    d.b(8); d.b(0x0b); d.b(comm); d.b(2); d.b(0x02); d.b(0x0d); d.b(0x00); d.b(kStrNet);           // IAD: CDC, NCM
    d.b(9); d.b(4); d.b(comm); d.b(0); d.b(1); d.b(0x02); d.b(0x0d); d.b(0x00); d.b(kStrNet);      // communications interface (NCM)
    d.b(5); d.b(0x24); d.b(0x00); d.w(0x0110);                                                     // header
    d.b(5); d.b(0x24); d.b(0x06); d.b(comm); d.b(data);                                            // union
    d.b(13); d.b(0x24); d.b(0x0f); d.b(kStrNetMac);                                                // Ethernet networking: iMACAddress,
    d.w(0); d.w(0); d.w(kNetMaxSegment); d.w(0); d.b(0);                                           //   no statistics, 1514, no filters
    d.b(6); d.b(0x24); d.b(0x1a); d.w(0x0100); d.b(0x01);                                          // NCM 1.0: SetEthernetPacketFilter
    d.b(7); d.b(5); d.b(uint8_t(0x80 | kNetNotifyEp)); d.b(0x03); d.w(kNotifyMps);
    d.b(highSpeed ? kNotifyIntervalHs : kNotifyIntervalFs);
    d.b(9); d.b(4); d.b(data); d.b(0); d.b(0); d.b(0x0a); d.b(0x00); d.b(0x01); d.b(kStrNet);      // data, alternate 0: no endpoints
    d.b(9); d.b(4); d.b(data); d.b(1); d.b(2); d.b(0x0a); d.b(0x00); d.b(0x01); d.b(kStrNet);      // data, alternate 1 (NTB protocol)
    d.b(7); d.b(5); d.b(kNetBulkEp); d.b(0x02); d.w(mps); d.b(0);                                  // bulk OUT
    d.b(7); d.b(5); d.b(uint8_t(0x80 | kNetBulkEp)); d.b(0x02); d.w(mps); d.b(0);                  // bulk IN
  }
  if (cap >= 4) { out[2] = uint8_t(d.len); out[3] = uint8_t(d.len >> 8); }
  return d.len;
}

// count: kStringCountAcm for the ACM-only device, kStringCount with the network function. Strings 3 (iSerialNumber) and 8
// (iMACAddress) come from the unit identity (setUnitHwSerial); kStrings holds the legacy values they start as.
inline unsigned stringDescriptor(uint8_t *out, unsigned cap, unsigned index, unsigned count = kStringCountAcm)
{
  DescWriter d{out, cap, 0};
  if (index == 0) { d.b(4); d.b(3); d.w(0x0409); return d.len; }
  if (index >= count || index >= kStringCount) return 0;
  const UnitIdentity &id = unitIdentity();
  const char *s = index == kStrSerial ? id.serial : index == kStrNetMac ? id.netMacHex : kStrings[index];
  unsigned n = 0;
  while (s[n]) ++n;
  d.b(uint8_t(2 + 2 * n)); d.b(3);
  for (unsigned i = 0; i < n; ++i) d.w(uint8_t(s[i]));
  return d.len;
}

}  // namespace pianousb
