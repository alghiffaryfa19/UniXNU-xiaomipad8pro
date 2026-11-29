// SPDX-License-Identifier: BSD-2-Clause-Patent
// The input boost's event (2026-11-22, the owner's "touch/input boost"; docs/drivers/thermal.md section 15): every input kext tells
// PianoThermal that it just sent macOS a HID report, without a link dependency: callPlatformFunction("piano-perf-input", source) on
// the registered PianoThermal service, at most once per kMinGapNs per kext. PianoThermal stamps the time, wakes its thread when no
// input boost holds, and raises the CPU floors for piano-cpufreq-input-ms after the last report (its own rules decide; nothing here).
// Call notify() only where the kext calls IOHIDDevice::handleReport (thread context, no spin lock held): the first call looks the
// service up (IOService::copyMatchingService), later ones only call it. A kext without PianoThermal in the collection pays one failed
// lookup per second at most.
// The same event also goes to PianoDpu ("PianoDpuInput", 2026-11-29): its idle refresh (DpuIdle.h) returns the panel to 120 Hz at the
// first input report, before WindowServer's first frame for it. Looked up the same way, independently of PianoThermal.
#ifndef PIANO_PERF_INPUT_H
#define PIANO_PERF_INPUT_H
#include <IOKit/IOService.h>
#include <libkern/c++/OSSymbol.h>
#include <kern/clock.h>
#include <mach/mach_time.h>

namespace pianoperf {

enum Source : uint32_t { kTouch = 1, kKeyboard = 2, kPointer = 3, kButtons = 4 };

class InputNotifier {
 public:
  static constexpr uint64_t kMinGapNs = 8000000ull;    // 8 ms: one event per frame at 120 Hz is plenty
  static constexpr uint64_t kRetryNs = 1000000000ull;  // a missing PianoThermal is looked up again after 1 s

  void notify(uint32_t source)
  {
    const uint64_t now = nowNs();
    if (lastNs_ && now - lastNs_ < kMinGapNs) return;
    lastNs_ = now;
    if (IOService *dpu = cached(dpu_, dpuLookupNs_, now, "PianoDpu")) {
      if (!dpuSym_) dpuSym_ = OSSymbol::withCStringNoCopy("PianoDpuInput");
      if (dpuSym_ && !dpu->isInactive())
        dpu->callPlatformFunction(dpuSym_, false, reinterpret_cast<void *>(uintptr_t(source)), nullptr, nullptr, nullptr);
    }
    IOService *svc = cached(svc_, lookupNs_, now, "PianoThermal");
    if (!svc || svc->isInactive()) return;
    if (!sym_) sym_ = OSSymbol::withCStringNoCopy("piano-perf-input");
    if (sym_) svc->callPlatformFunction(sym_, false, reinterpret_cast<void *>(uintptr_t(source)), nullptr, nullptr, nullptr);
    ++sent_;
  }
  uint32_t sent() const { return sent_; }

 private:
  static uint64_t nowNs()
  {
    uint64_t ns;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns;
  }
  static IOService *lookup(const char *cls)
  {
    OSDictionary *match = IOService::serviceMatching(cls);
    IOService *s = match ? IOService::copyMatchingService(match) : nullptr;
    OSSafeReleaseNULL(match);
    return s;   // retained, kept for the boot
  }
  // The service cached in slot, looked up at most once per kRetryNs while missing.
  static IOService *cached(IOService *&slot, uint64_t &lookupNs, uint64_t now, const char *cls)
  {
    IOService *svc = __atomic_load_n(&slot, __ATOMIC_ACQUIRE);
    if (svc) return svc;
    if (lookupNs && now - lookupNs < kRetryNs) return nullptr;
    lookupNs = now;
    svc = lookup(cls);
    if (!svc) return nullptr;
    IOService *expected = nullptr;
    if (!__atomic_compare_exchange_n(&slot, &expected, svc, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
      svc->release();   // another thread cached it first
      svc = expected;
    }
    return svc;
  }
  IOService *svc_ = nullptr, *dpu_ = nullptr;
  const OSSymbol *sym_ = nullptr, *dpuSym_ = nullptr;
  uint64_t lastNs_ = 0, lookupNs_ = 0, dpuLookupNs_ = 0;
  uint32_t sent_ = 0;
};

}  // namespace pianoperf

#endif
