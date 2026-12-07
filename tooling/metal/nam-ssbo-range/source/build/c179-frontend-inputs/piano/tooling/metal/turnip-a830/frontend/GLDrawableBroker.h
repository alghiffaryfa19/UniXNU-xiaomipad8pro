// SPDX-License-Identifier: MIT
// Broker ABI and IOSurface port setup adapted from UniXNU/NativeMetal,
// b83570b54f1b309fd2b6df0950a21d980fca0490 and ea665bea1b2b85d9381bc3fee534d1d365aa78ef.
#pragma once
#include <IOKit/IOKitLib.h>
#include <IOSurface/IOSurface.h>
#include <dlfcn.h>

static constexpr uint32_t kNBGLBrokerQuery = 20;
static constexpr uint32_t kNBGLBrokerRegister = 21;
static constexpr uint32_t kNBGLBrokerUnregister = 22;

static inline IOReturn nbOpenGLDrawableBroker(uint64_t registryID, io_connect_t &connection) {
    CFMutableDictionaryRef match = registryID ? IORegistryEntryIDMatching(registryID) :
        IOServiceMatching("AGXAccelerator");
    if (!match) return kIOReturnNoMemory;

    io_iterator_t services = IO_OBJECT_NULL;
    IOReturn status = IOServiceGetMatchingServices(kIOMainPortDefault, match, &services);
    if (status != kIOReturnSuccess) return status;
    if (services == IO_OBJECT_NULL) return kIOReturnNotFound;

    io_service_t service = IOIteratorNext(services);
    io_service_t extra = IOIteratorNext(services);
    IOObjectRelease(services);
    if (extra != IO_OBJECT_NULL) {
        IOObjectRelease(extra);
        IOObjectRelease(service);
        return kIOReturnExclusiveAccess;
    }
    if (service == IO_OBJECT_NULL) return kIOReturnNotFound;

    status = IOServiceOpen(service, mach_task_self(), 0, &connection);
    IOObjectRelease(service);
    if (status == kIOReturnSuccess && connection == IO_OBJECT_NULL) return kIOReturnNotOpen;
    return status;
}

static inline mach_port_t nbGLBrokerCreatePort(IOSurfaceRef surface) {
    using CreatePortWithOptions = mach_port_t (*)(IOSurfaceRef, uint64_t);
    static const auto create = reinterpret_cast<CreatePortWithOptions>(
        dlsym(RTLD_DEFAULT, "IOSurfaceCreateMachPortWithOptions"));
    // Option 0x2 skips the port's IOSurface use count. The public constructor
    // would keep IOSurfaceIsInUse true while the broker holds the send right.
    return create ? create(surface, 2) : MACH_PORT_NULL;
}
