// SPDX-License-Identifier: GPL-2.0-or-later
// Smc.h: what piano's AppleSMC stand-in answers (docs/policy.md section 12), portable C++ so the host test (tests/smc_host.cpp)
// runs the same code as the kext (AppleSmc.cpp).
//
// Why a stand-in at all: macOS offers the three-option Energy Mode (Automatic / Low Power / High Power) in System Settings > Battery
// only when IOKit's IOPMFeatureIsAvailable("HighPowerMode") is true on AC and on battery. For a model that is not on IOKit's own
// list (Mac17,11 is not) that is true only if an IOService of class AppleSMC answers the SMC key 'MSHP' with the byte 1 through its
// user client (IOKit.framework smcSupportsHPM -> _smcReadKey -> callSMCFunction; 27.3, read on the decoded shared cache). piano has no
// SMC, so this answers that one key and says "not found" for every other key and command: nothing else is emulated, nothing is
// stored, no write has an effect.
//
// The call it serves: IOServiceOpen(AppleSMC, type), then IOConnectCallMethod selector 0 (open, no arguments), selector 2 (one
// parameter structure in, the same structure out), selector 1 (close). The structure (only the fields below are read or written):
//   0x00 u32 key (four characters, the first in the high byte: 'MSHP' = 0x4d534850)
//   0x1c u32 keyInfo.dataSize    (command 9 answers it; commands 5 and 6 carry the caller's size in)
//   0x20 u32 keyInfo.dataType    (command 9 answers it: 'ui8 ')
//   0x24 u8  keyInfo.dataAttributes
//   0x28 u8  result              (0 success, 0x84 key not found)
//   0x2a u8  command             (5 read, 6 write, 8 key by index, 9 key info)
//   0x30 ... data bytes          (32 in the 80-byte form IOKit and powerd send, 120 in the 168-byte form of powerd's and
//                                 thermalmonitord's larger calls)
// IOKit reads a key as command 9 (key info: dataSize) then command 5 with that size, and copies the data bytes in reverse order;
// for one byte the order does not matter. smcSupportsHPM caches the first read per process (a later read only repeats whether the
// first one succeeded), so "off" must be "key absent" (or no service), never the byte 0.
//
// The 27.3 charge-limit trio (the private evidence notes, AppleSmartBatteryManager's readShippingChargeLimitData /
// writeShippingChargeLimitSystemStatus): 'BSEC' ui8 (bit0 ShipChargeLimitSupported | bit1 Enabled | bit2 Compliant, bit3 pending:
// 0x7 engaged at the hold, 0x1 supported-off), 'BSCL' ui8 (ShipChargeLimitStatus: 1 off / 2 engaged; the one writable key: a write
// is forwarded into PianoPower's validated, revision-checked charge-limit transaction, byte 1 off, anything else on at 80/75) and
// 'BSEI' ui8 (ShipChargeLimitUiSoc, the applied stop SoC: answered only while the limit is engaged, never the byte 0). The keys
// mirror PianoPower's applied state, read through its registry node before the call (the shared contract; no new user-client
// selectors), so a read only flips once the transaction actually applied. Everything here stays host-portable (tests/smc_host.cpp).
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <string.h>

namespace pianosmc {

constexpr size_t kKeyAt = 0x00, kDataSizeAt = 0x1c, kDataTypeAt = 0x20, kDataAttrAt = 0x24, kResultAt = 0x28, kStatusAt = 0x29,
                 kCommandAt = 0x2a, kBytesAt = 0x30;
constexpr size_t kSmallBytes = 0x50;   // IOKit.framework's callSMCFunction, powerd's reads and writes
constexpr size_t kLargeBytes = 0xa8;   // powerd's 'zEPD' probe, thermalmonitord's sensor exchange writes
constexpr size_t kMinBytes = kBytesAt + 1, kMaxBytes = 0x200;   // what selector 2 accepts (the structure is inline)

enum : uint8_t { kCmdRead = 5, kCmdWrite = 6, kCmdKeyByIndex = 8, kCmdKeyInfo = 9 };
enum : uint8_t { kSuccess = 0x00, kKeyNotFound = 0x84 };
// The user client's selectors.
enum : uint32_t { kSelOpen = 0, kSelClose = 1, kSelCall = 2 };

constexpr uint32_t key4(char a, char b, char c, char d)
{
  return uint32_t(uint8_t(a)) << 24 | uint32_t(uint8_t(b)) << 16 | uint32_t(uint8_t(c)) << 8 | uint32_t(uint8_t(d));
}
constexpr uint32_t kKeyMSHP = key4('M', 'S', 'H', 'P');   // High Power Mode supported (byte, 1)
constexpr uint32_t kKeyBSEC = key4('B', 'S', 'E', 'C');   // ship-charge-limit capability flags (byte, bit0|1|2)
constexpr uint32_t kKeyBSCL = key4('B', 'S', 'C', 'L');   // ship-charge-limit status (byte, 1 off / 2 engaged; writable)
constexpr uint32_t kKeyBSEI = key4('B', 'S', 'E', 'I');   // ship-charge-limit stop SoC (byte, the applied 80; absent when off)
constexpr uint32_t kTypeUi8 = key4('u', 'i', '8', ' ');
constexpr uint8_t kAttrRead = 0x80;                          // readable; no 0x04 (byte order) bit: a single byte either way
constexpr uint8_t kBSCLOff = 1, kBSCLEngaged = 2;            // the 'BSCL' status byte, both directions
constexpr uint8_t kBSECSupported = 0x1, kBSECEnabled = 0x2, kBSECCompliant = 0x4;

// The four characters of a key for a log line ('?' for anything not printable).
inline void keyText(uint32_t key, char out[5])
{
  for (int i = 0; i < 4; ++i) {
    const uint8_t c = uint8_t(key >> (24 - 8 * i));
    out[i] = (c >= 0x20 && c < 0x7f) ? char(c) : '?';
  }
  out[4] = 0;
}

inline uint32_t getU32(const uint8_t *p) { return uint32_t(p[0]) | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24; }
inline void putU32(uint8_t *p, uint32_t v)
{
  p[0] = uint8_t(v);
  p[1] = uint8_t(v >> 8);
  p[2] = uint8_t(v >> 16);
  p[3] = uint8_t(v >> 24);
}

struct Config {
  bool mshp = true;       // piano-smc-mshp: answer 'MSHP' (0: every key not found, the service still there: the "SMC without keys" A/B)
  bool shipLimit = true;  // piano-smc-shiplimit: the 'BSEC'/'BSCL'/'BSEI' trio from PianoPower's applied state (0: not found)
};

// PianoPower's applied ship-limit state, read through its registry node before one selector-2 call (20261201-smc-battery). Without
// a node that carries the scalars (no PianoPower, or the policy off) present stays false and the trio is "not found": no
// charge-limit machinery is advertised behind nothing.
struct ShipLimit {
  bool present = false;   // the applied state was read (PianoShipLimitEnabled/Stop/Hold answered)
  bool enabled = false;   // the limit is engaged ('BSCL' 2, 'BSEC' bit1)
  bool hold = false;      // at the hold ('BSEC' bit2 Compliant)
  uint8_t stop = 80;      // the applied stop SoC ('BSEI')
  void *user = nullptr;                          // opaque, handed back to write()
  int (*write)(void *user, uint8_t byte) = nullptr;   // a 'BSCL' write (1 off, else on): 0 queued, nonzero refused
};

// The client types the service lets open (piano-smc): bit N = type N. IOKit.framework's callSMCFunction and powerd open type 1
// (all the Energy Mode path needs); libSMC (CoreBrightness, thermalmonitord's sensor exchange and other libSMC users) opens type 0,
// which level 1 refuses, so those clients stay on their "cannot open the SMC" path exactly as without the stand-in.
constexpr uint32_t typeMaskForLevel(uint32_t level) { return level >= 2 ? 0x3u : level == 1 ? 0x2u : 0u; }
constexpr bool typeAllowed(uint32_t mask, uint32_t type) { return type < 32 && (mask >> type & 1u); }

// What one selector-2 call was, for the counters and the log.
struct Call {
  int ret = 0;          // 0 answered; kBadSize when the structure sizes are refused (the kext returns kIOReturnBadArgument)
  uint32_t key = 0;
  uint8_t command = 0;
  uint8_t result = 0;
  bool mshp = false;    // the MSHP byte was given (command 5) or its size (command 9)
  bool ship = false;    // a ship-limit trio key was given (answered, or a 'BSCL' write forwarded)
};
constexpr int kBadSize = -1;

// One selector-2 call: echo the input header, then write the result and payload. The buffers may overlap. 'MSHP' is answered
// exactly as before regardless of the state; the ship-limit trio only with config.shipLimit and a present state (a 'BSCL' write
// runs the sink in the caller's thread, outside every lock of the kext's own counters).
inline Call answer(const Config &config, const ShipLimit &ship, const uint8_t *in, size_t inBytes, uint8_t *out, size_t outBytes)
{
  Call c;
  if (!in || !out || inBytes < kMinBytes || inBytes > kMaxBytes || outBytes < kMinBytes || outBytes > kMaxBytes) {
    c.ret = kBadSize;
    return c;
  }
  c.key = getU32(in + kKeyAt);
  c.command = in[kCommandAt];
  const uint8_t dataByte = in[kBytesAt];   // before the echo: the buffers may overlap (an in-place call zeroes the data bytes)
  if (out != in) memmove(out, in, kBytesAt);
  memset(out + kBytesAt, 0, outBytes - kBytesAt);
  out[kStatusAt] = 0;
  const bool shipKey = config.shipLimit && ship.present &&
                       ((c.key == kKeyBSEC && (c.command == kCmdKeyInfo || c.command == kCmdRead)) ||
                        (c.key == kKeyBSCL &&
                         (c.command == kCmdKeyInfo || c.command == kCmdRead || (c.command == kCmdWrite && ship.write))) ||
                        (c.key == kKeyBSEI && ship.enabled && (c.command == kCmdKeyInfo || c.command == kCmdRead)));
  const bool ours = (config.mshp && c.key == kKeyMSHP && (c.command == kCmdKeyInfo || c.command == kCmdRead)) || shipKey;
  if (!ours) {
    putU32(out + kDataSizeAt, 0);
    putU32(out + kDataTypeAt, 0);
    out[kDataAttrAt] = 0;
    out[kResultAt] = c.result = kKeyNotFound;
    return c;
  }
  if (!shipKey) c.mshp = true;
  else c.ship = true;
  putU32(out + kDataTypeAt, kTypeUi8);
  out[kDataAttrAt] = kAttrRead;
  putU32(out + kDataSizeAt, 1);
  if (!shipKey) {
    if (c.command == kCmdRead) out[kBytesAt] = 1;
  } else if (c.command == kCmdWrite) {
    // 'BSCL' only: the byte goes to PianoPower's transaction; the read value flips when it applied, never before.
    if (!ship.write || ship.write(ship.user, dataByte) != 0) {
      putU32(out + kDataSizeAt, 0);
      putU32(out + kDataTypeAt, 0);
      out[kDataAttrAt] = 0;
      out[kResultAt] = c.result = kKeyNotFound;
      return c;
    }
  } else if (c.command == kCmdRead) {
    out[kBytesAt] = c.key == kKeyBSEC ? uint8_t(kBSECSupported | (ship.enabled ? kBSECEnabled : 0u) | (ship.hold ? kBSECCompliant : 0u))
                                      : c.key == kKeyBSCL ? (ship.enabled ? kBSCLEngaged : kBSCLOff)
                                                          : ship.stop;   // 'BSEI': only reachable with the limit engaged
  }
  out[kResultAt] = c.result = kSuccess;
  return c;
}

// The 'MSHP'-only form (byte-identical to the stand-in before the trio): every key but 'MSHP' is "not found".
inline Call answer(const Config &config, const uint8_t *in, size_t inBytes, uint8_t *out, size_t outBytes)
{
  ShipLimit none;
  return answer(config, none, in, inBytes, out, outBytes);
}

// The U1 gate (docs/policy.md 12.3): Apple's IOUSBHostFamily (AppleUSBHostResourcesTypeC) probes only when the device tree's
// product node carries usb-c-smc-pwr; then, for a port with usb-c-port-number or smc-port-number, it waits for an AppleSMC service
// without a timeout and calls it as an AppleSMCFamily without a null check. This stand-in is no AppleSMCFamily, so it is not
// published on a device tree with that property.
constexpr const char *kUsbcSmcPowerProperty = "usb-c-smc-pwr";

}  // namespace pianosmc
