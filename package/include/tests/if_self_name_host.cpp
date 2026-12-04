// SPDX-License-Identifier: GPL-2.0-or-later
// Host test of PianoIfSelfName.h. Two parts:
//  1. the request loop against a model of IONetworkStack (appears late, refuses, the namer gets there first, never appears);
//  2. a model of configd's InterfaceNamer decisions (configd ifnamer.c: lookupInterfaceByAddress, builtinAvailable,
//     nameInterfaceUsingOther, handleAlreadyNamedInterface) on the database the second unit had on 2026-12-05: without the
//     kernel naming the built-in interface with a new address becomes en3 (the failure as measured), with it it is en0 and the
//     database heals in the same boot.
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "PianoIfSelfName.h"

using namespace pianoifname;

static int failures;
#define CHECK(cond)                                                              \
  do {                                                                           \
    if (!(cond)) {                                                               \
      std::printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);              \
      ++failures;                                                                \
    }                                                                            \
  } while (0)

// ---- part 1: the stack's model
struct FakeStack {
  uint32_t now = 0;
  uint32_t stackAt = 0;        // the stack registers at this time
  uint32_t acceptFrom = 0;     // requests before this time are refused (the interface is not in the published state yet)
  uint32_t namerAt = ~0u;      // configd names the interface itself at this time (unit namerUnit)
  uint32_t namerUnit = 3;
  bool isNamed = false;
  uint32_t unit = ~0u;
  uint32_t requests = 0, requestsWithoutStack = 0, requestsWhileNamed = 0, slept = 0;

  void tick()
  {
    if (!isNamed && now >= namerAt) {
      isNamed = true;
      unit = namerUnit;
    }
  }
  bool named(uint32_t &u)
  {
    tick();
    if (isNamed) u = unit;
    return isNamed;
  }
  bool stack() { return now >= stackAt; }
  int request()
  {
    ++requests;
    if (now < stackAt) ++requestsWithoutStack;
    tick();
    if (isNamed) {
      ++requestsWhileNamed;
      return 0x2c0;   // the stack refuses a named interface
    }
    if (now < acceptFrom) return 0x2db;   // kIOReturnNoSpace-like: not in the published state
    isNamed = true;
    unit = 0;
    return 0;
  }
  void sleepMs(uint32_t ms)
  {
    now += ms;
    slept += ms;
  }
};

// ---- part 2: the namer's model (only what decides a unit)
struct Record {
  std::string prefix;
  uint32_t unit;
  std::string mac, path, type;
  bool builtin;
};
struct Interface {
  std::string prefix, mac, path, type;
  bool builtin;
  bool named = false;
  uint32_t unit = ~0u;
};
struct Namer {
  std::vector<Record> db;

  Record *byAddress(const Interface &i)
  {
    for (Record &r : db)
      if (r.prefix == i.prefix && r.mac == i.mac) return &r;
    return nullptr;
  }
  bool builtinAvailable(const Interface &i, uint32_t unit)
  {
    for (const Record &r : db)
      if (r.prefix == i.prefix && r.unit == unit) return r.path == i.path;   // same slot: only the same registry path reuses it
    return true;
  }
  uint32_t nextUnit(const std::string &prefix)
  {
    uint32_t next = 0;
    for (const Record &r : db)
      if (r.prefix == prefix && r.unit + 1 > next) next = r.unit + 1;
    return next;
  }
  void replace(const Interface &i)   // PersistentInterfaceListReplaceInterface: drop the address's and the unit's records, insert
  {
    std::vector<Record> kept;
    for (const Record &r : db)
      if (!(r.prefix == i.prefix && (r.mac == i.mac || r.unit == i.unit))) kept.push_back(r);
    kept.push_back({i.prefix, i.unit, i.mac, i.path, i.type, i.builtin});
    db = kept;
  }
  // The interface as configd meets it (after the registry went quiet): returns its unit.
  uint32_t meet(Interface &i)
  {
    if (i.named) {   // handleAlreadyNamedInterface
      replace(i);
      return i.unit;
    }
    if (Record *r = byAddress(i)) {   // "Assigned unit N (from database)"
      i.unit = r->unit;
    } else {
      // no eligible match here: the stored built-in record is of another interface type (IEEE80211 against Ethernet)
      uint32_t unit = 0;   // the first built-in of this prefix
      if (!i.builtin || !builtinAvailable(i, unit)) unit = nextUnit(i.prefix);
      i.unit = unit;
    }
    i.named = true;
    i.path = i.path.substr(0, i.path.rfind('/') + 1) + i.prefix + std::to_string(i.unit);
    replace(i);
    return i.unit;
  }
};

static std::vector<Record> pad2Database()
{
  // The second unit's database before its first boot with the unit's own address (addresses shortened).
  return {{"en", 0, "old-constant", "IOService:/IOResources/PianoWifi80211/en0", "IEEE80211", true},
          {"en", 1, "usb-legacy", "IOService:/PianoDwc3/PianoUsbNet/en1", "Ethernet", false},
          {"en", 2, "usb-unit", "IOService:/PianoDwc3/PianoUsbNet/en2", "Ethernet", false}};
}

int main()
{
  // ---- 1. the loop
  {   // the stack is there and takes the request: one request, no sleep
    FakeStack s;
    const Result r = nameUnit0(s, 3000);
    CHECK(r.outcome == kNamedByUs && r.unit == 0 && r.attempts == 1 && r.waitedMs == 0 && s.slept == 0);
  }
  {   // the stack appears 200 ms later: no request before it is there, then en0
    FakeStack s;
    s.stackAt = 200;
    s.acceptFrom = 200;
    const Result r = nameUnit0(s, 3000);
    CHECK(r.outcome == kNamedByUs && r.unit == 0 && r.attempts == 1 && r.waitedMs == 200 && s.requestsWithoutStack == 0);
  }
  {   // the stack is there but the interface is not published to it for another 50 ms: retried, then en0
    FakeStack s;
    s.acceptFrom = 50;
    const Result r = nameUnit0(s, 3000);
    CHECK(r.outcome == kNamedByUs && r.unit == 0 && r.attempts == 6 && r.waitedMs == 50);
  }
  {   // fail open: no stack within the budget: nothing asked, the result says so, and the wait is bounded by the budget
    FakeStack s;
    s.stackAt = 1u << 30;
    const Result r = nameUnit0(s, 500);
    CHECK(r.outcome == kNoStack && r.attempts == 0 && r.unit == ~0u && r.waitedMs == 500 && s.requests == 0);
  }
  {   // fail open: the stack refuses throughout: bounded, the last error kept
    FakeStack s;
    s.acceptFrom = 1u << 30;
    const Result r = nameUnit0(s, 300);
    CHECK(r.outcome == kRefused && r.lastError != 0 && r.unit == ~0u && r.waitedMs == 300 && r.attempts == 31);
  }
  {   // the namer was first (it named the interface before the stack took us): left alone, never a request on a named one
    FakeStack s;
    s.stackAt = 400;
    s.namerAt = 100;
    const Result r = nameUnit0(s, 3000);
    CHECK(r.outcome == kAlreadyNamed && r.unit == 3 && r.attempts == 0 && s.requestsWhileNamed == 0);
  }
  {   // already named at the call: nothing is done at all
    FakeStack s;
    s.namerAt = 0;
    const Result r = nameUnit0(s, 3000);
    CHECK(r.outcome == kAlreadyNamed && r.unit == 3 && r.attempts == 0 && r.waitedMs == 0);
  }
  {   // a zero budget asks once and returns
    FakeStack s;
    s.acceptFrom = 1u << 30;
    const Result r = nameUnit0(s, 0);
    CHECK(r.outcome == kRefused && r.attempts == 1 && r.waitedMs == 0);
  }
  for (Outcome o : {kNamedByUs, kAlreadyNamed, kNoStack, kRefused}) CHECK(std::strlen(outcomeName(o)) > 10);

  // ---- 2. what it changes for the namer
  {   // the failure as measured (2026-12-05 04:34, the second unit): the placeholder with the new address is en3, Wi-Fi follows
    Namer n{pad2Database()};
    Interface null{"en", "unit-address", "IOService:/IOResources/PianoNullEthernet/IOEthernetInterface", "Ethernet", true};
    CHECK(n.meet(null) == 3);
    Interface wifi{"en", "unit-address", "IOService:/IOResources/PianoWifi80211/IOEthernetInterface", "IEEE80211", true};
    CHECK(n.meet(wifi) == 3);
    bool en0Stale = false;
    for (const Record &r : n.db) en0Stale = en0Stale || (r.unit == 0 && r.mac == "old-constant");
    CHECK(en0Stale);   // the old record stays and blocks unit 0 on every later boot too
  }
  {   // with the kernel naming: the placeholder is en0 before the namer meets it; the database heals; Wi-Fi is en0 by address
    Namer n{pad2Database()};
    FakeStack s;
    const Result r = nameUnit0(s, 3000);
    CHECK(r.outcome == kNamedByUs && r.unit == 0);
    Interface null{"en", "unit-address", "IOService:/IOResources/PianoNullEthernet/en0", "Ethernet", true, true, r.unit};
    CHECK(n.meet(null) == 0);
    CHECK(n.db.size() == 3);
    for (const Record &rec : n.db) CHECK(rec.mac != "old-constant" && (rec.unit != 0 || rec.mac == "unit-address"));
    Interface wifi{"en", "unit-address", "IOService:/IOResources/PianoWifi80211/IOEthernetInterface", "IEEE80211", true};
    CHECK(n.meet(wifi) == 0);
  }
  {   // the database as the failed boot left it (en0 stale, en3 = the unit's address): one boot with the kernel naming repairs it
    Namer n{pad2Database()};
    n.db.push_back({"en", 3, "unit-address", "IOService:/IOResources/PianoWifi80211/en3", "IEEE80211", true});
    Interface null{"en", "unit-address", "IOService:/IOResources/PianoNullEthernet/en0", "Ethernet", true, true, 0};
    CHECK(n.meet(null) == 0);
    CHECK(n.db.size() == 3);   // both the stale en0 record and the en3 record are gone
    Interface wifi{"en", "unit-address", "IOService:/IOResources/PianoWifi80211/IOEthernetInterface", "IEEE80211", true};
    CHECK(n.meet(wifi) == 0);
  }
  {   // Wi-Fi takes en0 over before configd ever met the placeholder (a fast radio): its own kernel naming still gives en0
    Namer n{pad2Database()};
    Interface wifi{"en", "unit-address", "IOService:/IOResources/PianoWifi80211/en0", "IEEE80211", true, true, 0};
    CHECK(n.meet(wifi) == 0 && n.db.size() == 3);
  }
  {   // a first install (no record for the prefix's unit 0): en0 with or without the kernel naming — no regression there
    Namer n{{}};
    Interface null{"en", "unit-address", "IOService:/IOResources/PianoNullEthernet/IOEthernetInterface", "Ethernet", true};
    CHECK(n.meet(null) == 0);
  }
  {   // fail open keeps today's behaviour: the namer was first (en3 from its database); we leave it and say so
    FakeStack s;
    s.namerAt = 0;
    s.namerUnit = 3;
    const Result r = nameUnit0(s, 3000);
    CHECK(r.outcome == kAlreadyNamed && r.unit == 3);
  }

  if (failures) {
    std::printf("if_self_name_host: %d check(s) FAILED\n", failures);
    return 1;
  }
  std::printf("if_self_name_host: all checks passed (a new address: en3 without the kernel naming, en0 with it)\n");
  return 0;
}
