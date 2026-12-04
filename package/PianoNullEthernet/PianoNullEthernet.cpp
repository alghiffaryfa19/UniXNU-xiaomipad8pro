// SPDX-License-Identifier: GPL-2.0-or-later
// PianoNullEthernet: a built-in en0 with no hardware behind it, for native macOS 27 on piano until a real network exists (Wi-Fi, USB).
// A fixed locally administered MAC, link up, every packet dropped.
//
// Why it exists: IOTimeSyncClockManager derives the TimeSync clock identifier from a built-in network interface's MAC. Without one the
// clock never registers, clocksyncd waits for it, and WindowServer (QuartzCore's TimeSync clock) waits on clocksyncd, so the login
// session never shows (2026-11-11 on the tablet: with this interface logind, loginwindow and WindowServer start and WindowServer opens
// the display; without it they hang). IOTimeSyncClockManager looks once, at its start: the descriptor (tooling/k27/kext/
// PianoNullEthernet.json) gates IOTimeSyncRootService on the resource published here, once the interface is matched.
//
// The controller of the VM-era Ethernet kext without its virtio-net transport (provenance: UPSTREAM).
#include <IOKit/IOLib.h>
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-anon-enum-enum-conversion"   // the family's headers mix anonymous enums
#define __PRIVATE_SPI__   // the shipped family uses IONetworkController's reserved slots 2-5 (outputStart ... networkInterfaceNotification)
#include <IOKit/network/IOEthernetController.h>
#include <IOKit/network/IOEthernetInterface.h>
#include <IOKit/network/IONetworkMedium.h>
#include <IOKit/network/IOOutputQueue.h>   // kIOReturnOutputDropped
#pragma clang diagnostic pop
#include "PianoUnitMac.h"   // en0's address is the unit's (the device tree's, else made from the hardware serial)

namespace {
constexpr UInt64 linkSpeed = 1000 * 1000000ULL;
// The stand-down is for the boot: an instance that IOResources' matching starts later (any published resource re-runs it) does
// not come back as en0 (boot 10m-en0: a second instance took en0 again during launchd's boot tasks).
bool sStoodDown;
}

class PianoNullEthernet : public IOEthernetController {
    OSDeclareDefaultStructors(PianoNullEthernet)

    IOEthernetInterface *fInterface = nullptr;
    // The unit's own address (PianoUnitMac.h), set at start before the family reads it. Until 2026-12-05 this was one source
    // constant on every tablet, and PianoWifi's station took the same one: two tablets were one station to an access point.
    IOEthernetAddress fAddress = {{0x02, 0x50, 0x49, 0x41, 0x4e, 0x01}};
    pianounitmac::Source fAddressSource = pianounitmac::kSourceLegacy;
    UInt64 fTxDrops = 0;

public:
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
    IOReturn getHardwareAddress(IOEthernetAddress *address) override { *address = fAddress; return kIOReturnSuccess; }
    IOReturn enable(IONetworkInterface *) override { return kIOReturnSuccess; }
    IOReturn disable(IONetworkInterface *) override { return kIOReturnSuccess; }
    // IOBSD is up (our IOResourceMatch), and the family's wait for it from start() needs IOResources matched, which it is not while
    // IOResources' own matching starts us: a deadlock whenever IOBSD is published inside IOResources' first match (seen in the source).
    UInt32 getFeatures() const override { return kIONetworkFeatureNoBSDWait; }
    UInt32 outputPacket(mbuf_t packet, void *) override { ++fTxDrops; freePacket(packet); return kIOReturnOutputDropped; }
    IOReturn setPromiscuousMode(bool) override { return kIOReturnSuccess; }
    IOReturn setMulticastMode(bool) override { return kIOReturnSuccess; }
    IOReturn setMulticastList(IOEthernetAddress *, UInt32) override { return kIOReturnSuccess; }
    // piano-wifi-en0=1: PianoWifiEthernet takes en0 over and asks this controller to stand down (callPlatformFunction
    // "PianoNullEthernetStandDown", found by its class): the interface is detached synchronously, so that IONetworkStack drops it,
    // and the BSD name en0 with it, before Wi-Fi's interface is registered as the primary built-in one (boots 10j and 10k-en0: a
    // terminate() of the controller left en0 the null's).
    using IOEthernetController::callPlatformFunction;
    IOReturn callPlatformFunction(const OSSymbol *functionName, bool waitForFunction, void *param1, void *param2, void *param3,
                                  void *param4) override;
};

OSDefineMetaClassAndStructors(PianoNullEthernet, IOEthernetController)

bool PianoNullEthernet::start(IOService *provider)
{
    if (sStoodDown) {
        IOLog("PianoNullEthernet: not started again: en0 is Wi-Fi's for this boot (piano-wifi-en0=1)\n");
        return false;
    }
    // Before the family's start: it reads getHardwareAddress() there (IOMACAddress), and configd names en0 by this address. The
    // Wi-Fi station takes the same address from the same place (PianoWifi level 6), so en0 keeps one address across the hand-over.
    {
        const pianounitmac::Result unit = pianoUnitMacFromDeviceTree();
        for (unsigned i = 0; i < 6; ++i) fAddress.bytes[i] = unit.mac[i];
        fAddressSource = unit.source;
    }
    if (!IOEthernetController::start(provider))
        return false;
    OSDictionary *media = OSDictionary::withCapacity(1);
    IONetworkMedium *medium = IONetworkMedium::medium(IOMediumType(kIOMediumEthernetAuto) | IOMediumType(kIOMediumOptionFullDuplex), linkSpeed);
    if (!media || !medium || !IONetworkMedium::addMedium(media, medium) || !publishMediumDictionary(media)) {
        OSSafeReleaseNULL(media);
        OSSafeReleaseNULL(medium);
        IOLog("PianoNullEthernet: cannot publish the medium\n");
        return false;
    }
    media->release();
    setSelectedMedium(medium);
    setLinkStatus(kIONetworkLinkValid | kIONetworkLinkActive, medium, linkSpeed);
    medium->release();
    if (!attachInterface(reinterpret_cast<IONetworkInterface **>(&fInterface), false)) {
        IOLog("PianoNullEthernet: cannot attach the interface\n");
        return false;
    }
    // IOTimeSyncClockManager takes the clock identifier from the built-in interfaces only (the interface copies IOBuiltin from the
    // controller's provider, IOResources here): mark it built-in, register it, then release IOTimeSyncRootService's gate.
    fInterface->setProperty(kIOBuiltin, true);
    fInterface->registerService(kIOServiceSynchronous);
    publishResource("PianoNullEthernet");
    // The address is never logged whole (a unit's address is private): its first three bytes and where it came from.
    const uint8_t *m = fAddress.bytes;
    IOLog("PianoNullEthernet: en0 (built-in, no hardware: every packet dropped), MAC %02x:%02x:%02x:..: %s; TimeSync released\n",
          m[0], m[1], m[2], pianounitmac::sourceName(fAddressSource));
    return true;
}

IOReturn PianoNullEthernet::callPlatformFunction(const OSSymbol *functionName, bool waitForFunction, void *param1, void *param2,
                                                void *param3, void *param4)
{
    if (functionName && functionName->isEqualTo("PianoNullEthernetStandDown")) {
        if (!fInterface)
            return kIOReturnSuccess;
        sStoodDown = true;
        IOLog("PianoNullEthernet: en0 stands down for Wi-Fi (piano-wifi-en0=1): the interface is detached (synchronously)\n");
        detachInterface(fInterface, true);
        OSSafeReleaseNULL(fInterface);
        IOLog("PianoNullEthernet: the interface is detached; %llu packet(s) were dropped while it was en0\n", fTxDrops);
        return kIOReturnSuccess;
    }
    return IOEthernetController::callPlatformFunction(functionName, waitForFunction, param1, param2, param3, param4);
}

void PianoNullEthernet::stop(IOService *provider)
{
    if (fInterface) {
        detachInterface(fInterface);
        OSSafeReleaseNULL(fInterface);
    }
    IOEthernetController::stop(provider);
}
