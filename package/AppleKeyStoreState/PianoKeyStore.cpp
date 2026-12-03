// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, Leo Zhang. All rights reserved.
// Piano's board side of AppleKeyStoreState (package/AppleKeyStoreState/UPSTREAM): the functions NativeKeyStoreEvents.cpp asks the
// platform for. Following UniXNU-sheng's KeyStoreProbe.cpp (NOTICE in UPSTREAM), as a kext of its own instead of kernel code.
//   piano-aks=1          the AppleKeyStore service and its user client (without it: no service, the state before this driver)
//   piano-aks-sls=N      the lock state aks_get_device_state reports (default 0 = unlocked; 3 = MobileKeyBag's "no passcode")
// The wrapping identity is /chosen unique-chip-id (the ADT's, tooling/adt/make-piano-adt.py --unique-chip-id): it must stay the same
// for the keychain's items to open after a rebuild. One console line per selector the first time it is called and whenever its
// answer changes between success and failure, with the calling process (externalMethod runs on the caller's thread): the census of
// what macOS asks and who asks it. Opens that the sandbox refuses (iokit-open-user-client AppleKeyStoreUserClient, e.g. linkd,
// ContextStoreAgent: their 27.3 profiles do not allow this class) never reach this driver; that is stock macOS behaviour.
#include "../include/PianoDriverDefaults.h"
#include <IOKit/IOLib.h>
#include <IOKit/IORegistryEntry.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <libkern/c++/OSData.h>
#include <pexpert/pexpert.h>
#include <sys/proc.h>

extern "C" {
volatile uint32_t native_aks_opens, native_aks_calls, native_aks_refused_opens;
static constexpr unsigned kSelectors = 256;
static volatile uint8_t aks_seen[kSelectors];   // 0 never, 1 last answer succeeded, 2 last answer failed

bool native_aks_state_enabled(void) {
    static int cached = -1;
    if (cached < 0) {
        unsigned value = pianoboot::kDefaultAksLevel;
        PE_parse_boot_argn("piano-aks", &value, sizeof(value));
        cached = value == 1;
    }
    return cached == 1;
}
uint32_t native_aks_lock_state(void) {
    static int cached = -1;
    if (cached < 0) {
        unsigned value = 0;
        if (!PE_parse_boot_argn("piano-aks-sls", &value, sizeof(value)) || value > 7) value = 0;
        cached = (int)value;
    }
    return (uint32_t)cached;
}
void native_keyevents_open_refused(void) {
    native_aks_refused_opens = native_aks_refused_opens + 1;
}
size_t native_aks_device_id(uint8_t *out, size_t capacity) {
    IORegistryEntry *chosen = IORegistryEntry::fromPath("/chosen", gIODTPlane);
    OSData *id = chosen ? OSDynamicCast(OSData, chosen->getProperty("unique-chip-id")) : nullptr;
    size_t n = 0;
    if (id && id->getLength() >= 8 && id->getLength() <= capacity) {
        const uint8_t *bytes = static_cast<const uint8_t *>(id->getBytesNoCopy());
        bool nonzero = false;
        for (unsigned i = 0; i < id->getLength(); ++i) { out[i] = bytes[i]; nonzero |= bytes[i] != 0; }
        if (nonzero) n = id->getLength();
    }
    if (chosen) chosen->release();
    static bool reported;
    if (!reported) { reported = true; IOLog("AppleKeyStoreState: wrapping identity %s (%u bytes)\n", n ? "unique-chip-id" : "MISSING", (unsigned)n); }
    return n;
}
void native_aks_opened(void) {
    uint32_t opens = native_aks_opens + 1;
    native_aks_opens = opens;
    if (opens == 1) IOLog("AppleKeyStoreState: first user client opened (piano-aks=1, lock state %u)\n", native_aks_lock_state());
}
void native_aks_call(uint32_t selector, int32_t result) {
    native_aks_calls = native_aks_calls + 1;
    uint8_t now = result ? 2 : 1;
    if (selector < kSelectors) {
        if (aks_seen[selector] == now) return;
        aks_seen[selector] = now;
    }
    char name[32] = {};
    proc_selfname(name, sizeof name);
    IOLog("AppleKeyStoreState: selector %u rc=0x%x (%s) by %s[%d]\n", selector, (unsigned)result, result ? "refused" : "answered",
          name, proc_selfpid());
}
}
