// SPDX-License-Identifier: GPL-2.0-or-later
// Host test of PianoUnitMac.h: en0's address is the unit's, never the shared source constant when the device tree says who the
// unit is. The failure shape it guards (2026-12-05): two tablets with the same en0 address on one access point; the one that
// joined last held the pairwise key and the other was deaf to every unicast frame.
#include <cstdio>
#include <cstring>
#include <set>
#include <string>

#include "PianoUnitMac.h"

using namespace pianounitmac;

static int failures;
#define CHECK(cond)                                                              \
  do {                                                                           \
    if (!(cond)) {                                                               \
      std::printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);              \
      ++failures;                                                                \
    }                                                                            \
  } while (0)

static std::string hex(const uint8_t *m)
{
  char text[18];
  std::snprintf(text, sizeof text, "%02x:%02x:%02x:%02x:%02x:%02x", m[0], m[1], m[2], m[3], m[4], m[5]);
  return text;
}

int main()
{
  const uint8_t legacy[6] = {0x02, 0x50, 0x49, 0x41, 0x4e, 0x01};
  const char pad1[] = "0a1b2c3d", pad2[] = "9f8e7d6c";   // two made-up ABL serials as the ADT carries one (string and NUL)

  // The failure shape: the device tree carries the retired shared constant (every ADT built before 2026-12-05). With a hardware
  // serial each unit gets its own address; the two tablets that collided no longer do.
  const Result a = resolve(legacy, 6, pad1, sizeof pad1), b = resolve(legacy, 6, pad2, sizeof pad2);
  CHECK(a.source == kSourceSerial && b.source == kSourceSerial);
  CHECK(std::memcmp(a.mac, b.mac, 6) != 0);
  CHECK(std::memcmp(a.mac, legacy, 6) != 0 && std::memcmp(b.mac, legacy, 6) != 0);
  for (const Result *r : {&a, &b}) {
    CHECK(usable(r->mac));                                    // unicast, not zeros
    CHECK((r->mac[0] & 2) != 0);                              // locally administered: it is made up, not assigned
    CHECK(r->mac[0] == 0x02 && r->mac[1] == 0x50 && r->mac[2] == 0x49);
    CHECK(r->mac[3] != 0x41);                                 // outside the retired constants' and the USB identities' space
    CHECK(!sharedConstant(r->mac));
  }
  // One unit, one address: the same serial gives the same address on every boot and in either case, with or without the NUL.
  uint8_t again[6], upper[6], bare[6];
  CHECK(fromSerial(pad2, sizeof pad2, again) && std::memcmp(again, b.mac, 6) == 0);
  CHECK(fromSerial("9F8E7D6C", 9, upper) && std::memcmp(upper, b.mac, 6) == 0);
  CHECK(fromSerial(pad2, 8, bare) && std::memcmp(bare, b.mac, 6) == 0);

  // The device tree's own unit address wins (the factory address the per-unit ADT build fills in), byte for byte.
  const uint8_t factory[6] = {0x00, 0x11, 0x22, 0x33, 0x44, 0x55};   // a made-up globally administered address
  const Result f = resolve(factory, 6, pad2, sizeof pad2);
  CHECK(f.source == kSourceSystemFirmware && std::memcmp(f.mac, factory, 6) == 0);
  // A locally administered unit address there is taken too (a build that wrote the serial's address into the tree).
  const Result g = resolve(b.mac, 6, pad1, sizeof pad1);
  CHECK(g.source == kSourceSystemFirmware && std::memcmp(g.mac, b.mac, 6) == 0);

  // Fail closed on a device-tree value that is no station address: zeros, a group address, all ones, a wrong length, and every
  // retired shared constant (4e:01 to 4e:04) fall through to the serial, never onto the air as they are.
  const uint8_t zeros[6] = {}, group[6] = {0x01, 0x00, 0x5e, 0x00, 0x00, 0x01}, ones[6] = {0xff, 0xff, 0xff, 0xff, 0xff, 0xff};
  CHECK(resolve(zeros, 6, pad2, sizeof pad2).source == kSourceSerial);
  CHECK(resolve(group, 6, pad2, sizeof pad2).source == kSourceSerial);
  CHECK(resolve(ones, 6, pad2, sizeof pad2).source == kSourceSerial);
  CHECK(resolve(factory, 5, pad2, sizeof pad2).source == kSourceSerial);
  CHECK(resolve(factory, 8, pad2, sizeof pad2).source == kSourceSerial);
  CHECK(resolve(nullptr, 0, pad2, sizeof pad2).source == kSourceSerial);
  for (uint8_t last = 1; last <= 4; ++last) {
    const uint8_t shared[6] = {0x02, 0x50, 0x49, 0x41, 0x4e, last};
    CHECK(sharedConstant(shared) && !unitAddress(shared, 6));
    CHECK(resolve(shared, 6, pad2, sizeof pad2).source == kSourceSerial);
  }
  const uint8_t near1[6] = {0x02, 0x50, 0x49, 0x41, 0x4e, 0x05}, near2[6] = {0x02, 0x50, 0x49, 0x41, 0x4f, 0x01};
  CHECK(!sharedConstant(near1) && !sharedConstant(near2));    // only the four constants are retired, not their neighbours

  // No unit identity at all (the VM, an old ADT): the retired constant, and the source says so (the caller logs it).
  const Result none = resolve(legacy, 6, nullptr, 0);
  CHECK(none.source == kSourceLegacy && std::memcmp(none.mac, legacy, 6) == 0);
  // A serial that is not eight hex digits is no identity either.
  for (const char *bad : {"", "9f8e7d6", "9f8e7d6c0", "9f8e7d6g", "0x8e7d6c", "9f e7d6c"}) {
    uint8_t out[6];
    CHECK(!fromSerial(bad, std::strlen(bad) + 1, out));
    CHECK(resolve(legacy, 6, bad, std::strlen(bad) + 1).source == kSourceLegacy);
  }
  CHECK(std::strstr(sourceName(kSourceLegacy), "shared") != nullptr);
  CHECK(std::strstr(sourceName(kSourceSystemFirmware), "mac-address-wifi0") != nullptr);

  // A fleet of serials: every address valid and outside 02:50:49:41. The made-up address has 24 bits of the serial's hash, so
  // two given units share one with a chance of 1 in 16.7 million; among 4096 units a few pairs may (the birthday bound), which
  // only matters for two of them on one network, and the unit's factory address in the device tree is the first source anyway.
  std::set<std::string> seen;
  for (unsigned i = 0; i < 4096; ++i) {
    char serial[9];
    std::snprintf(serial, sizeof serial, "%08x", (i & 1 ? 0x9f8e0000u : 0x0a1b0000u) + i * 0x9e37u);
    uint8_t out[6];
    CHECK(fromSerial(serial, 9, out));
    CHECK(usable(out) && out[3] != 0x41 && !sharedConstant(out));
    seen.insert(hex(out));
  }
  CHECK(seen.size() >= 4090);
  // Neighbouring serials (one production batch) never share one: the hash spreads a one-digit change over all 24 bits.
  std::set<std::string> batch;
  for (unsigned i = 0; i < 256; ++i) {
    char serial[9];
    std::snprintf(serial, sizeof serial, "%08x", 0x9f8e7d00u + i);
    uint8_t out[6];
    CHECK(fromSerial(serial, 9, out));
    batch.insert(hex(out));
  }
  CHECK(batch.size() == 256);

  if (failures) {
    std::printf("unit_mac_host: %d check(s) FAILED\n", failures);
    return 1;
  }
  std::printf("unit_mac_host: all checks passed (two serials give two addresses, neither the retired constant)\n");
  return 0;
}
