// SPDX-License-Identifier: GPL-2.0-or-later
// PianoIfSelfName.h: the built-in en0 takes unit 0 in the kernel, instead of waiting for configd's InterfaceNamer to pick one.
//
// Why it exists (2026-12-05, docs/drivers/wifi.md "en0 names itself"): configd names an interface by its address
// (/Library/Preferences/SystemConfiguration/NetworkInterfaces.plist). When en0's address changed from the shared constant to
// the unit's own (PianoUnitMac.h), the first boot found no record with the new address; for an unknown built-in interface the
// namer reuses unit 0 only if the stored record's IOPathMatch equals the new interface's registry path, which it never does
// here (the record: ".../PianoWifi80211/en0"; PianoNullEthernet before it is named: ".../PianoNullEthernet/IOEthernetInterface"),
// so it took the next free unit: en3. The Wi-Fi interface then followed its address into en3, and nothing was en0 any more.
// The same would happen on every unit whose address is new to its database: a first install, a restored Data volume, a
// repaired tablet. A database edit before the boot does not hold either (configd writes its in-memory copy back).
//
// What this does: xnu's own in-kernel naming, the one it uses for a network root before any namer runs
// (iokit/bsddev/IOKitBSDInit.cpp IORegisterNetworkInterface): a dictionary with IOInterfaceUnit = 0 and the interface's
// IOPathMatch, handed to IONetworkStack::setProperties from a kernel thread (IONetworkStack accepts the kernel task without
// the namer's entitlement and, with no command given, takes the lowest free unit from the one asked for). The interface is
// then en0 before configd sees it; configd finds it "already named" and replaces whatever its database held for that address
// and for that unit (ifnamer.c handleAlreadyNamedInterface, PersistentInterfaceListReplaceInterface), so the database heals
// itself on that boot and needs no per-unit seed.
//
// Fail open: when the stack is not there in time or refuses, nothing is changed and configd names the interface as before.
// The loop below is the whole policy and has no kernel dependency (host test: package/include/tests/if_self_name_host.cpp).
#pragma once
#include <stdint.h>

namespace pianoifname {

enum Outcome : uint8_t {
  kNamedByUs = 1,     // the stack took our request and the interface carries a unit
  kAlreadyNamed = 2,  // somebody (configd) had named it before we could ask: left alone
  kNoStack = 3,       // IONetworkStack never appeared within the budget: left to configd
  kRefused = 4,       // the stack was there and refused every request within the budget: left to configd
};

struct Result {
  Outcome outcome;
  uint32_t unit;       // the unit the interface carries (kNamedByUs, kAlreadyNamed), else ~0
  uint32_t attempts;   // requests sent
  uint32_t waitedMs;
  int lastError;       // the last request's error (0: accepted)
};

constexpr uint32_t kStepMs = 10;

// Ops: bool named(uint32_t &unit)   the interface carries a unit now
//      bool stack()                 IONetworkStack is registered
//      int request()                ask for unit 0 (0: accepted)
//      void sleepMs(uint32_t)
// One request at a time, and never one while the interface already has a unit or the stack is not there: a request the stack
// refuses is logged by it, so the loop does not hammer.
template <typename Ops>
Result nameUnit0(Ops &ops, uint32_t budgetMs)
{
  Result r{kNoStack, ~0u, 0, 0, 0};
  bool stackSeen = false, accepted = false;
  for (;;) {
    uint32_t unit = ~0u;
    if (ops.named(unit)) {
      r.outcome = accepted ? kNamedByUs : kAlreadyNamed;
      r.unit = unit;
      return r;
    }
    if (ops.stack()) {
      stackSeen = true;
      r.lastError = ops.request();
      ++r.attempts;
      accepted = r.lastError == 0;
      if (accepted && ops.named(unit)) {
        r.outcome = kNamedByUs;
        r.unit = unit;
        return r;
      }
    }
    if (r.waitedMs >= budgetMs) {
      r.outcome = stackSeen ? kRefused : kNoStack;
      return r;
    }
    ops.sleepMs(kStepMs);
    r.waitedMs += kStepMs;
  }
}

inline const char *outcomeName(Outcome outcome)
{
  switch (outcome) {
    case kNamedByUs: return "named in the kernel";
    case kAlreadyNamed: return "already named by the namer (left alone)";
    case kNoStack: return "NOT named here: IONetworkStack did not appear in time (configd names it)";
    case kRefused: break;
  }
  return "NOT named here: IONetworkStack refused the request (configd names it)";
}

}  // namespace pianoifname

#if defined(KERNEL) && defined(__cplusplus)
#include <IOKit/IOKitKeys.h>   // kIOPathMatchKey
#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <IOKit/network/IONetworkInterface.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>

// Ask IONetworkStack for unit 0 for a registered built-in interface. Kernel threads only (the stack checks the calling task);
// blocks for at most budgetMs. The caller holds a reference on the interface for the call.
inline pianoifname::Result pianoIfNameUnit0(IONetworkInterface *netif, uint32_t budgetMs)
{
  struct Ops {
    IONetworkInterface *netif;
    IOService *stackService = nullptr;
    bool named(uint32_t &unit)
    {
      OSObject *o = netif->copyProperty("IOInterfaceUnit");
      OSNumber *n = OSDynamicCast(OSNumber, o);
      // the unit alone is not a name: the family sets it together with the BSD name when the stack attaches the interface
      OSObject *bsd = netif->copyProperty("BSD Name");
      const bool is = n && OSDynamicCast(OSString, bsd);
      if (is) unit = n->unsigned32BitValue();
      OSSafeReleaseNULL(o);
      OSSafeReleaseNULL(bsd);
      return is;
    }
    bool stack()
    {
      if (stackService) return true;
      OSDictionary *matching = IOService::serviceMatching("IONetworkStack");
      if (!matching) return false;
      stackService = IOService::copyMatchingService(matching);
      matching->release();
      return stackService != nullptr;
    }
    int request()
    {
      enum { kMaxPath = 512 };
      char *path = static_cast<char *>(IOMalloc(kMaxPath));
      if (!path) return kIOReturnNoMemory;
      int length = kMaxPath;
      IOReturn rc = kIOReturnError;
      OSDictionary *dict = OSDictionary::withCapacity(2);
      OSNumber *zero = OSNumber::withNumber(0ULL, 32);
      OSString *where = netif->getPath(path, &length, gIOServicePlane) ? OSString::withCString(path) : nullptr;
      if (dict && zero && where) {
        dict->setObject("IOInterfaceUnit", zero);
        dict->setObject(kIOPathMatchKey, where);
        rc = stackService->setProperties(dict);
      }
      OSSafeReleaseNULL(where);
      OSSafeReleaseNULL(zero);
      OSSafeReleaseNULL(dict);
      IOFree(path, kMaxPath);
      return rc;
    }
    void sleepMs(uint32_t ms) { IOSleep(ms); }
  } ops{netif};
  const pianoifname::Result r = pianoifname::nameUnit0(ops, budgetMs);
  OSSafeReleaseNULL(ops.stackService);
  return r;
}
#endif
