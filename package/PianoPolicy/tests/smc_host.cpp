// SPDX-License-Identifier: GPL-2.0-or-later
// Host test of the AppleSMC stand-in's answers (Smc.h) against the 27.3 clients' call sequences, as read on the decoded shared cache
// and in powerd (docs/policy.md section 12): IOKit.framework's _smcReadKey (key info, then a read of that size, the bytes copied in
// reverse) and smcSupportsHPM (true only for "read succeeded and the byte is 1", cached per process); powerd's own read (with its
// byte-order flag), its two-step write (key info first: a missing key is never written) and its 168-byte 'zEPD' probe;
// thermalmonitord's 168-byte sensor exchange writes; key by index; refused sizes; 'MSHP' off (piano-smc-mshp=0); the client types
// per level (libSMC's type 0 refused at level 1).
//   c++ -std=c++20 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -I.. smc_host.cpp -o /tmp/smc_host && /tmp/smc_host
#include "Smc.h"
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <vector>

using namespace pianosmc;
static int failures, checks;
#define CHECK(c) do { ++checks; if (!(c)) { std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++failures; } } while (0)

// Model selector 2 for the client call sequences below.
struct Smc {
  Config config;
  int calls = 0;
  int call(const uint8_t *in, size_t inBytes, uint8_t *out, size_t outBytes)
  {
    ++calls;
    const Call c = answer(config, in, inBytes, out, outBytes);
    return c.ret == 0 ? 0 : int(0xe00002c2);   // kIOReturnBadArgument
  }
};

// IOKit.framework _smcReadKey (0x184efb730): returns kIOReturnSuccess (0), 0xe00002f0 (not found) or 0xe00002c9; *size is in/out.
static uint32_t iokitReadKey(Smc &smc, uint32_t key, uint8_t *dest, uint8_t *size)
{
  uint8_t in[kSmallBytes] = {}, out[kSmallBytes] = {};
  std::memset(dest, 0, *size);
  putU32(in + kKeyAt, key);
  in[kCommandAt] = kCmdKeyInfo;
  smc.call(in, sizeof in, out, sizeof out);
  if (out[kResultAt]) return out[kResultAt] == kKeyNotFound ? 0xe00002f0u : 0xe00002c9u;
  const uint32_t info = getU32(out + kDataSizeAt);
  std::memset(in, 0, sizeof in);
  putU32(in + kKeyAt, key);
  in[kCommandAt] = kCmdRead;
  putU32(in + kDataSizeAt, info);
  std::memset(out, 0, sizeof out);
  const uint32_t ret = uint32_t(smc.call(in, sizeof in, out, sizeof out));
  if (out[kResultAt]) return out[kResultAt] == kKeyNotFound ? 0xe00002f0u : 0xe00002c9u;
  // the count is min(*size, the size it sent), the bytes reversed
  uint32_t n = getU32(in + kDataSizeAt);
  if (n < *size) *size = uint8_t(n);
  for (uint32_t i = 0; i < *size; ++i) dest[i] = out[kBytesAt + (*size - 1 - i)];
  return ret;
}

// IOKit.framework smcSupportsHPM (0x184efb8a4): one read of 'MSHP' per process, cached.
struct Process {
  uint32_t cached = 0xe0000001u;
  bool byteWasOne = false;
  bool supportsHPM(Smc *smc)
  {
    bool one = true;   // a later call answers only "the first read succeeded" (the byte flag starts at 1)
    if (cached == 0xe0000001u) {
      uint8_t byte = 0, size = 1;
      cached = smc ? iokitReadKey(*smc, kKeyMSHP, &byte, &size) : 0xe00002f0u;   // no service: callSMCFunction's 0xe00002f0
      byteWasOne = byte == 1;
      one = byteWasOne;
    }
    return cached == 0 && one;
  }
};

// powerd's two-step write (sub_10005ff50 / sub_1000606bc): key info; result 0 -> command 6 with the caller's bytes; else the error.
static uint32_t powerdWrite(Smc &smc, uint32_t key, const uint8_t *data, uint32_t len, size_t bytes, int *writes)
{
  std::vector<uint8_t> in(bytes, 0), out(bytes, 0);
  putU32(in.data() + kKeyAt, key);
  in[kCommandAt] = kCmdKeyInfo;
  smc.call(in.data(), bytes, out.data(), bytes);
  if (out[kResultAt]) return out[kResultAt] == kKeyNotFound ? 0xe00002f0u : 0xe00002c9u;
  ++*writes;
  std::fill(in.begin(), in.end(), 0);
  putU32(in.data() + kKeyAt, key);
  in[kCommandAt] = kCmdWrite;
  putU32(in.data() + kDataSizeAt, getU32(out.data() + kDataSizeAt));
  std::memcpy(in.data() + kBytesAt, data, len);
  std::fill(out.begin(), out.end(), 0);
  const uint32_t ret = uint32_t(smc.call(in.data(), bytes, out.data(), bytes));
  return out[kResultAt] ? 0xe00002c9u : ret;
}

static void sizeBoundaries()
{
  for (size_t inBytes : {kMinBytes, kSmallBytes, kLargeBytes, kMaxBytes}) {
    for (size_t outBytes : {kMinBytes, kSmallBytes, kLargeBytes, kMaxBytes}) {
      for (uint8_t command : {kCmdRead, kCmdWrite, kCmdKeyByIndex, kCmdKeyInfo}) {
        const bool supported = command == kCmdKeyInfo || command == kCmdRead;
        const uint8_t result = supported ? kSuccess : kKeyNotFound;
        std::vector<uint8_t> in(inBytes, 0xa5), out(outBytes + 1, 0xee);
        putU32(in.data() + kKeyAt, kKeyMSHP);
        putU32(in.data() + kDataSizeAt, UINT32_MAX);
        in[kCommandAt] = command;
        // Exercise both separate buffers and exact aliasing.
        auto staged = in;
        staged.resize(std::max(inBytes, outBytes) + 1, 0xee);
        const uint8_t guard = staged[outBytes];
        const Call separate = answer(Config(), in.data(), inBytes, out.data(), outBytes);
        const Call inplace = answer(Config(), staged.data(), inBytes, staged.data(), outBytes);
        CHECK(separate.ret == 0 && separate.mshp == supported && separate.result == result);
        CHECK(inplace.ret == 0 && inplace.mshp == supported && inplace.result == result);
        CHECK(separate.key == kKeyMSHP && inplace.key == kKeyMSHP && separate.command == command && inplace.command == command);
        CHECK(std::equal(out.begin(), out.end() - 1, staged.begin()));
        CHECK(out.back() == 0xee && staged[outBytes] == guard);
        CHECK(getU32(out.data() + kKeyAt) == kKeyMSHP && out[kCommandAt] == command && out[kStatusAt] == 0);
        CHECK(out[kResultAt] == result && getU32(out.data() + kDataSizeAt) == (supported ? 1u : 0u));
        CHECK(getU32(out.data() + kDataTypeAt) == (supported ? kTypeUi8 : 0u));
        CHECK(out[kDataAttrAt] == (supported ? kAttrRead : 0));
        CHECK(out[kBytesAt] == (command == kCmdRead ? 1 : 0));
        CHECK(std::all_of(out.begin() + kMinBytes, out.end() - 1, [](uint8_t byte) { return byte == 0; }));
      }
    }
  }
  uint8_t in[kMinBytes] = {}, out[kMinBytes];
  std::memset(out, 0xee, sizeof out);
  for (size_t invalid : {size_t(0), kMinBytes - 1, kMaxBytes + 1, SIZE_MAX}) {
    CHECK(answer(Config(), in, invalid, out, sizeof out).ret == kBadSize);
    CHECK(answer(Config(), in, sizeof in, out, invalid).ret == kBadSize);
  }
  CHECK(std::all_of(out, out + sizeof out, [](uint8_t byte) { return byte == 0xee; }));
}

static void overlappingFrames()
{
  for (size_t inBytes : {kMinBytes, kMaxBytes}) {
    for (size_t outBytes : {kMinBytes, kMaxBytes}) {
      for (uint8_t command : {kCmdRead, kCmdWrite, kCmdKeyInfo}) {
        for (int shift : {-47, -1, 1, 47}) {
          std::vector<uint8_t> storage(kMaxBytes + 100, 0xee);
          const size_t src = 50, dst = size_t(int(src) + shift);
          for (size_t i = 0; i < inBytes; ++i) storage[src + i] = uint8_t(i ^ 0x5a);
          putU32(storage.data() + src + kKeyAt, kKeyMSHP);
          storage[src + kCommandAt] = command;
          auto expected = storage;
          const Call separate = answer(Config(), storage.data() + src, inBytes, expected.data() + dst, outBytes);
          const Call overlap = answer(Config(), storage.data() + src, inBytes, storage.data() + dst, outBytes);
          CHECK(overlap.ret == 0 && overlap.key == kKeyMSHP && overlap.command == command);
          CHECK(overlap.mshp == separate.mshp && overlap.result == separate.result);
          CHECK(storage == expected);   // Includes all bytes outside the output frame.
        }
      }
    }
  }
}

// The 27.3 charge-limit trio (20261201-smc-battery): IOKit's two-step read (key info, then read) and powerd's two-step write,
// both through the state-aware answer(). 0 = answered, else the result byte.
static uint32_t shipCall(const Config &config, const ShipLimit &ship, uint8_t command, uint32_t key, uint8_t byte, uint8_t *outByte)
{
  uint8_t in[kSmallBytes] = {}, out[kSmallBytes] = {};
  if (outByte) *outByte = 0;   // a refused key never reaches the data step (iokitReadKey's zeroed destination)
  putU32(in + kKeyAt, key);
  in[kCommandAt] = kCmdKeyInfo;
  answer(config, ship, in, sizeof in, out, sizeof out);
  if (out[kResultAt]) return out[kResultAt];
  std::memset(in, 0, sizeof in);
  std::memset(out, 0, sizeof out);
  putU32(in + kKeyAt, key);
  in[kCommandAt] = command;
  putU32(in + kDataSizeAt, 1);
  in[kBytesAt] = byte;
  answer(config, ship, in, sizeof in, out, sizeof out);
  if (outByte) *outByte = out[kBytesAt];
  return out[kResultAt];
}

int main()
{
  sizeBoundaries();
  overlappingFrames();
  // 1. The Energy Mode path: IOKit reads 'MSHP' and gets 1; smcSupportsHPM true, and stays true (cached).
  {
    Smc smc;
    uint8_t byte = 0, size = 1;
    CHECK(iokitReadKey(smc, kKeyMSHP, &byte, &size) == 0);
    CHECK(byte == 1 && size == 1);
    CHECK(smc.calls == 2);
    Process p;
    CHECK(p.supportsHPM(&smc));
    CHECK(p.supportsHPM(&smc));
    CHECK(smc.calls == 4);   // the second answer came from the cache
    // a caller asking for more than the key's size still sees one byte of value, the rest 0
    uint8_t in[kSmallBytes] = {}, out[kSmallBytes];
    std::memset(out, 0xee, sizeof out);
    putU32(in + kKeyAt, kKeyMSHP);
    in[kCommandAt] = kCmdRead;
    putU32(in + kDataSizeAt, 4);
    std::memset(in + kBytesAt, 0x55, 32);   // the caller's own bytes are never reflected
    CHECK(smc.call(in, sizeof in, out, sizeof out) == 0);
    CHECK(out[kResultAt] == kSuccess && out[kBytesAt] == 1 && out[kBytesAt + 1] == 0 && out[kBytesAt + 31] == 0);
    CHECK(getU32(out + kKeyAt) == kKeyMSHP && out[kCommandAt] == kCmdRead);
    // key info: size 1, type 'ui8 ', readable, no byte-order bit (powerd's sub_100060954 tests bit 0x04)
    std::memset(in, 0, sizeof in);
    putU32(in + kKeyAt, kKeyMSHP);
    in[kCommandAt] = kCmdKeyInfo;
    CHECK(smc.call(in, sizeof in, out, sizeof out) == 0);
    CHECK(out[kResultAt] == kSuccess && getU32(out + kDataSizeAt) == 1 && getU32(out + kDataTypeAt) == kTypeUi8);
    CHECK((out[kDataAttrAt] & 0x04) == 0);
  }
  // 2. No service (piano-smc=0) and the service without 'MSHP' (piano-smc-mshp=0): no High Power Mode, never a cached "1".
  {
    Process none;
    CHECK(!none.supportsHPM(nullptr));
    Smc smc;
    smc.config.mshp = false;
    Process p;
    CHECK(!p.supportsHPM(&smc));
    CHECK(!p.supportsHPM(&smc));
    uint8_t byte = 7, size = 1;
    CHECK(iokitReadKey(smc, kKeyMSHP, &byte, &size) == 0xe00002f0u);
    CHECK(byte == 0);
  }
  // 3. Every other key IOKit or powerd reads is "not found" (smcSupportsSilentRunning's 'WKTP'; powerd's 'CLKU', 'CLWK'), in both
  //    structure sizes, with nothing in the answer's key info or bytes.
  {
    Smc smc;
    for (const uint32_t key : {key4('W', 'K', 'T', 'P'), key4('C', 'L', 'K', 'U'), key4('C', 'L', 'W', 'K'), key4('#', 'K', 'E', 'Y'),
                               key4('B', 'C', 'L', 'M'), key4('M', 'S', 'H', 'p'), 0u, 0xffffffffu}) {
      uint8_t byte = 0x5a, size = 1;
      CHECK(iokitReadKey(smc, key, &byte, &size) == 0xe00002f0u);
      CHECK(byte == 0);
      for (const size_t bytes : {kSmallBytes, kLargeBytes}) {
        std::vector<uint8_t> in(bytes, 0), out(bytes, 0xee);
        putU32(in.data() + kKeyAt, key);
        in[kCommandAt] = kCmdKeyInfo;
        putU32(in.data() + kDataSizeAt, 8);
        CHECK(smc.call(in.data(), bytes, out.data(), bytes) == 0);
        CHECK(out[kResultAt] == kKeyNotFound);
        CHECK(getU32(out.data() + kDataSizeAt) == 0 && getU32(out.data() + kDataTypeAt) == 0 && out[kDataAttrAt] == 0);
        bool zero = true;
        for (size_t i = kBytesAt; i < bytes; ++i) zero = zero && out[i] == 0;
        CHECK(zero);
      }
    }
  }
  // 4. Writes never happen: powerd's 'CLWK' write at sleep (2 bytes) and its 168-byte 'zEPD' write stop at the key info; a direct
  //    write command (thermalmonitord's sensor exchange: 'zETM' and the others, 168 bytes) is answered "not found", 'MSHP' included.
  {
    Smc smc;
    int writes = 0;
    const uint8_t clwk[2] = {0x00, 0x01};
    CHECK(powerdWrite(smc, key4('C', 'L', 'W', 'K'), clwk, 2, kSmallBytes, &writes) == 0xe00002f0u);
    const uint8_t on = 1;
    CHECK(powerdWrite(smc, key4('z', 'E', 'P', 'D'), &on, 1, kLargeBytes, &writes) == 0xe00002f0u);
    CHECK(writes == 0);
    for (const uint32_t key : {key4('z', 'E', 'T', 'M'), key4('z', 'E', 'C', 'm'), key4('z', 'E', 'A', 'R'), kKeyMSHP}) {
      std::vector<uint8_t> in(kLargeBytes, 0x33), out(kLargeBytes, 0);
      putU32(in.data() + kKeyAt, key);
      in[kCommandAt] = kCmdWrite;
      putU32(in.data() + kDataSizeAt, 120);
      CHECK(smc.call(in.data(), kLargeBytes, out.data(), kLargeBytes) == 0);
      CHECK(out[kResultAt] == kKeyNotFound && out[kBytesAt] == 0);
    }
    // MSHP still reads 1 after the attempted write: nothing is stored
    uint8_t byte = 0, size = 1;
    CHECK(iokitReadKey(smc, kKeyMSHP, &byte, &size) == 0 && byte == 1);
  }
  // 5. Other commands (key by index, unknown) are "not found"; in-place answers (out == in) behave the same.
  {
    for (const uint8_t command : {uint8_t(kCmdKeyByIndex), uint8_t(0), uint8_t(7), uint8_t(0xff)}) {
      uint8_t buf[kSmallBytes] = {};
      putU32(buf + kKeyAt, kKeyMSHP);
      buf[kCommandAt] = command;
      const Call c = answer(Config(), buf, sizeof buf, buf, sizeof buf);
      CHECK(c.ret == 0 && c.result == kKeyNotFound && !c.mshp && buf[kResultAt] == kKeyNotFound);
    }
    uint8_t buf[kSmallBytes] = {};
    putU32(buf + kKeyAt, kKeyMSHP);
    buf[kCommandAt] = kCmdRead;
    putU32(buf + kDataSizeAt, 1);
    const Call c = answer(Config(), buf, sizeof buf, buf, sizeof buf);
    CHECK(c.ret == 0 && c.mshp && buf[kResultAt] == kSuccess && buf[kBytesAt] == 1);
  }
  // 6. Sizes: below the data bytes, above the inline limit, or no buffer: refused; a larger output than input is zero-filled.
  {
    uint8_t in[kMaxBytes + 8] = {}, out[kMaxBytes + 8];
    putU32(in + kKeyAt, kKeyMSHP);
    in[kCommandAt] = kCmdKeyInfo;
    CHECK(answer(Config(), in, kBytesAt, out, kSmallBytes).ret == kBadSize);
    CHECK(answer(Config(), in, kSmallBytes, out, kBytesAt).ret == kBadSize);
    CHECK(answer(Config(), in, kMaxBytes + 1, out, kSmallBytes).ret == kBadSize);
    CHECK(answer(Config(), nullptr, kSmallBytes, out, kSmallBytes).ret == kBadSize);
    CHECK(answer(Config(), in, kSmallBytes, nullptr, kSmallBytes).ret == kBadSize);
    std::memset(out, 0xee, sizeof out);
    const Call c = answer(Config(), in, kSmallBytes, out, kLargeBytes);
    CHECK(c.ret == 0 && c.mshp && out[kResultAt] == kSuccess && getU32(out + kDataSizeAt) == 1 && out[kLargeBytes - 1] == 0);
    CHECK(answer(Config(), in, kMinBytes, out, kMinBytes).ret == 0);
    in[kCommandAt] = kCmdRead;
    for (uint32_t requested : {0u, 1u, 32u, UINT32_MAX}) {
      putU32(in + kDataSizeAt, requested);
      CHECK(answer(Config(), in, kMinBytes, out, kMinBytes).mshp);
      CHECK(getU32(out + kDataSizeAt) == 1 && out[kBytesAt] == 1);
    }
  }
  // 7. Client types per level: level 1 lets only type 1 open (IOKit.framework, powerd), level 2 also libSMC's type 0.
  {
    CHECK(typeMaskForLevel(0) == 0 && !typeAllowed(typeMaskForLevel(0), 1));
    CHECK(typeAllowed(typeMaskForLevel(1), 1) && !typeAllowed(typeMaskForLevel(1), 0) && !typeAllowed(typeMaskForLevel(1), 2));
    CHECK(typeAllowed(typeMaskForLevel(2), 0) && typeAllowed(typeMaskForLevel(2), 1) && !typeAllowed(typeMaskForLevel(2), 2));
    CHECK(!typeAllowed(0xffffffffu, 32) && !typeAllowed(0xffffffffu, 0xffffffffu));
    char t[5];
    keyText(kKeyMSHP, t);
    CHECK(std::strcmp(t, "MSHP") == 0);
    keyText(0x01020304u, t);
    CHECK(std::strcmp(t, "????") == 0);
  }
  // 8. The 27.3 ship-limit trio (20261201-smc-battery): read-only 'BSEC'/'BSEI', 'BSCL' read and write, all against
  //    PianoPower's applied state; without a state (present false) or with piano-smc-shiplimit=0 the trio is "not found".
  {
    const uint32_t trio[] = {kKeyBSEC, kKeyBSCL, kKeyBSEI};
    // no state: nothing is advertised behind nothing (no PianoPower node, or the policy off)
    {
      ShipLimit none;
      Smc smc;
      for (const uint32_t key : trio) {
        uint8_t byte = 0x5a;
        CHECK(shipCall(smc.config, none, kCmdRead, key, 0, &byte) == kKeyNotFound && byte == 0);
      }
      CHECK(shipCall(smc.config, none, kCmdWrite, kKeyBSCL, 1, nullptr) == kKeyNotFound);
    }
    // 'MSHP' answers the same literal bytes with a ship state present (even engaged and held, with a wired sink) as without:
    // the ship plumbing must not perturb the Energy Mode key, and the sink must never run for it.
    {
      int runs = 0;
      ShipLimit on;
      on.present = true;
      on.enabled = true;
      on.hold = true;
      on.stop = 80;
      on.user = &runs;
      on.write = [](void *user, uint8_t) { ++*static_cast<int *>(user); return 0; };
      for (const uint8_t command : {kCmdRead, kCmdWrite, kCmdKeyByIndex, kCmdKeyInfo}) {
        const bool supported = command == kCmdKeyInfo || command == kCmdRead;
        uint8_t in[kSmallBytes] = {}, out[kSmallBytes] = {};
        putU32(in + kKeyAt, kKeyMSHP);
        in[kCommandAt] = command;
        putU32(in + kDataSizeAt, 4);
        std::memset(in + kBytesAt, 0x33, 32);
        const Call c = answer(Config(), on, in, sizeof in, out, sizeof out);
        CHECK(c.ret == 0 && c.mshp == supported && !c.ship);
        CHECK(out[kResultAt] == (supported ? kSuccess : kKeyNotFound));
        CHECK(getU32(out + kDataSizeAt) == (supported ? 1u : 0u));
        CHECK(getU32(out + kDataTypeAt) == (supported ? kTypeUi8 : 0u));
        CHECK(out[kDataAttrAt] == (supported ? kAttrRead : 0));
        CHECK(out[kBytesAt] == (command == kCmdRead ? 1 : 0));
      }
      CHECK(runs == 0);
    }
    // an in-place BSCL write (out == in) still forwards the caller's byte: the answer's echo zeroed the data area first
    {
      struct Ctx { uint8_t sent = 0; int count = 0; } ctx;
      ShipLimit ship;
      ship.present = true;
      ship.enabled = true;
      ship.user = &ctx;
      ship.write = [](void *user, uint8_t byte) {
        Ctx *c = static_cast<Ctx *>(user);
        c->sent = byte;
        return ++c->count, 0;
      };
      for (const uint8_t want : {kBSCLOff, kBSCLEngaged}) {
        uint8_t buf[kSmallBytes] = {};
        putU32(buf + kKeyAt, kKeyBSCL);
        buf[kCommandAt] = kCmdWrite;
        putU32(buf + kDataSizeAt, 1);
        buf[kBytesAt] = want;
        const Call c = answer(Config(), ship, buf, sizeof buf, buf, sizeof buf);
        CHECK(c.ret == 0 && c.ship && c.result == kSuccess);
        CHECK(ctx.sent == want && getU32(buf + kKeyAt) == kKeyBSCL && buf[kCommandAt] == kCmdWrite && buf[kResultAt] == kSuccess);
      }
      CHECK(ctx.count == 2);
    }
    // supported-off (the scalars published, the limit not engaged): BSEC 0x1, BSCL 1, 'BSEI' absent (never the byte 0);
    // with piano-smc-shiplimit=0 the whole trio is "not found" again
    for (const bool disabled : {false, true}) {
      ShipLimit off;
      off.present = true;
      off.stop = 80;
      Config config;
      config.shipLimit = !disabled;
      uint8_t byte = 0x5a;
      const uint32_t want = disabled ? uint32_t(kKeyNotFound) : 0u;
      CHECK(shipCall(config, off, kCmdRead, kKeyBSEC, 0, &byte) == want && (disabled || byte == kBSECSupported));
      CHECK(shipCall(config, off, kCmdRead, kKeyBSCL, 0, &byte) == want && (disabled || byte == kBSCLOff));
      CHECK(shipCall(config, off, kCmdRead, kKeyBSEI, 0, &byte) == kKeyNotFound && byte == 0);
      CHECK(shipCall(config, off, kCmdKeyInfo, kKeyBSEC, 0, nullptr) == want);
    }
    // engaged (the hold not reached yet: compliant clear): BSEC 0x3, BSCL 2, BSEI = the applied stop
    {
      ShipLimit on;
      on.present = true;
      on.enabled = true;
      on.stop = 80;
      uint8_t byte = 0;
      CHECK(shipCall(Config(), on, kCmdRead, kKeyBSEC, 0, &byte) == 0 && byte == (kBSECSupported | kBSECEnabled));
      CHECK(shipCall(Config(), on, kCmdRead, kKeyBSCL, 0, &byte) == 0 && byte == kBSCLEngaged);
      CHECK(shipCall(Config(), on, kCmdRead, kKeyBSEI, 0, &byte) == 0 && byte == 80);
      on.stop = 95;
      CHECK(shipCall(Config(), on, kCmdRead, kKeyBSEI, 0, &byte) == 0 && byte == 95);
      // at the hold: compliant set -> 0x7, the engaged-hold shape Apple's bit layout names
      on.hold = true;
      CHECK(shipCall(Config(), on, kCmdRead, kKeyBSEC, 0, &byte) == 0 && byte == (kBSECSupported | kBSECEnabled | kBSECCompliant));
      CHECK(shipCall(Config(), on, kCmdRead, kKeyBSCL, 0, &byte) == 0 && byte == kBSCLEngaged);
    }
    // 'BSEI' with the limit off stays absent even in the key-info step; writes to read-only keys never run the sink
    {
      ShipLimit off;
      off.present = true;
      int writes = 0;
      ShipLimit counted = off;
      counted.user = &writes;
      counted.write = [](void *user, uint8_t) { ++*static_cast<int *>(user); return 0; };
      CHECK(shipCall(Config(), counted, kCmdKeyInfo, kKeyBSEI, 0, nullptr) == kKeyNotFound);
      for (const uint32_t key : {kKeyBSEC, kKeyBSEI}) {
        uint8_t byte = 0x5a;
        CHECK(shipCall(Config(), counted, kCmdWrite, key, 2, &byte) == kKeyNotFound && byte == 0);
      }
      CHECK(writes == 0);
    }
    // the one write: 'BSCL' 1 off, 2 (or any other byte) engaged; the sink's refusal is the stand-in's "not found"
    {
      struct Ctx { uint8_t sent = 0; int count = 0; } ctx;
      ShipLimit ok;
      ok.present = true;
      ok.enabled = true;
      ok.user = &ctx;
      ok.write = [](void *user, uint8_t byte) {
        Ctx *c = static_cast<Ctx *>(user);
        c->sent = byte;
        return ++c->count, 0;
      };
      uint8_t byte = 0;
      CHECK(shipCall(Config(), ok, kCmdWrite, kKeyBSCL, kBSCLOff, &byte) == 0);
      CHECK(ctx.sent == kBSCLOff && ctx.count == 1);
      CHECK(shipCall(Config(), ok, kCmdWrite, kKeyBSCL, kBSCLEngaged, &byte) == 0);
      CHECK(ctx.sent == kBSCLEngaged && ctx.count == 2);
      CHECK(shipCall(Config(), ok, kCmdWrite, kKeyBSCL, 7, &byte) == 0);
      CHECK(ctx.sent == 7 && ctx.count == 3);   // 2/other non-zero -> on: every byte but 1 reaches the transaction
      ShipLimit refusing = ok;
      refusing.write = [](void *, uint8_t) { return 1; };   // PianoPower would not queue it (busy/rev/not privileged)
      CHECK(shipCall(Config(), refusing, kCmdWrite, kKeyBSCL, kBSCLOff, &byte) == kKeyNotFound && byte == 0);
      CHECK(ctx.count == 3);
      // no sink wired: the write is refused without one
      ShipLimit sinkless = ok;
      sinkless.write = nullptr;
      CHECK(shipCall(Config(), sinkless, kCmdWrite, kKeyBSCL, kBSCLEngaged, &byte) == kKeyNotFound);
    }
    // sizes still refused around the trio exactly as for 'MSHP'
    {
      uint8_t in[kSmallBytes] = {}, out[kSmallBytes];
      putU32(in + kKeyAt, kKeyBSEC);
      in[kCommandAt] = kCmdKeyInfo;
      ShipLimit ship;
      ship.present = true;
      CHECK(answer(Config(), ship, in, kBytesAt, out, kSmallBytes).ret == kBadSize);
      CHECK(answer(Config(), ship, in, kSmallBytes, out, kBytesAt).ret == kBadSize);
    }
  }
  std::printf("smc_host: %d checks, %d failures\n", checks, failures);
  return failures ? 1 : 0;
}
