// SPDX-License-Identifier: MIT
#pragma once
#include "adapter/GpuScanoutClient.h"
#include <IOKit/IOKitLib.h>
#include <IOKit/IOMapTypes.h>
#include <pthread.h>

namespace windowscanout {

constexpr uint32_t kHandoffOpen = 0x4148;
constexpr uint32_t kScanoutMemory = 0x5343;
constexpr uint32_t kTunnelMagic = 0x4e544e4c;
constexpr uint32_t kTunnelProbe = 0xffffffff;
constexpr uint32_t kHandoffBase = 0x7000;

struct Connection {
    io_connect_t port = IO_OBJECT_NULL;
    uint32_t selector = 0;
    mach_vm_address_t address = 0;

    ~Connection() {
        if (address) IOConnectUnmapMemory64(port, kScanoutMemory, mach_task_self(), address);
        if (port) IOServiceClose(port);
    }

    bool probe() {
        const uint32_t request[] = {kTunnelMagic, kTunnelProbe};
        for (selector = 0; selector < 256; ++selector) {
            if (IOConnectCallStructMethod(port, selector, request, sizeof request, nullptr, nullptr) == kIOReturnSuccess)
                return true;
        }
        return false;
    }

    int call(uint32_t method, const void *in, size_t inSize, void *out, size_t outSize) const {
        struct {
            uint32_t magic, method;
            uint8_t payload[sizeof(NGPComplete)];
        } request = {kTunnelMagic, kHandoffBase + method, {}};
        if (inSize > sizeof request.payload) return kIOReturnBadArgument;
        if (inSize) memcpy(request.payload, in, inSize);
        return IOConnectCallStructMethod(port, selector, &request, offsetof(decltype(request), payload) + inSize,
                                         out, outSize ? &outSize : nullptr);
    }

    int map(uint64_t *mappedAddress, uint64_t *length) {
        mach_vm_size_t mappedLength = 0;
        const IOReturn result = IOConnectMapMemory64(port, kScanoutMemory, mach_task_self(), &address, &mappedLength,
                                                      kIOMapAnywhere | kIOMapInhibitCache);
        if (result == kIOReturnSuccess) {
            *mappedAddress = address;
            *length = mappedLength;
        }
        return result;
    }
};

static void serve(io_service_t accelerator, id<MTLDevice> device) {
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
    Connection link;
    const IOReturn opened = IOServiceOpen(accelerator, mach_task_self(), kHandoffOpen, &link.port);
    if (opened != kIOReturnSuccess || !link.port) {
        fprintf(stderr, "NAM scanout P0 e%x\n", (unsigned)opened);
        return;
    }
    if (!link.probe()) {
        fprintf(stderr, "NAM scanout P1\n");
        return;
    }
    const gpuscanout::Transport transport = {&link,
        [](void *context, uint32_t method, const void *in, size_t inSize, void *out, size_t outSize) {
            return static_cast<Connection *>(context)->call(method, in, inSize, out, outSize);
        },
        [](void *context, uint64_t *address, uint64_t *length) {
            return static_cast<Connection *>(context)->map(address, length);
        },
        nullptr,
        [](void *, const char *line) { fprintf(stderr, "%s\n", line); }};
    gpuscanout::Stats stats = {};
    gpuscanout::Client client;
    const bool ready = client.open(device, transport, &stats);
    fprintf(stderr, "NAM scanout P%d e%x\n", stats.step, (unsigned)stats.error);
    if (!ready) return;
    while (client.serveOne(500)) {}
    fprintf(stderr, "NAM scanout PX frames=%llu failures=%llu result=%d error=%x\n",
            (unsigned long long)stats.frames, (unsigned long long)stats.failures, stats.lastResult, (unsigned)stats.error);
}

static void start(io_service_t accelerator, id<MTLDevice> device) {
    [NSThread detachNewThreadWithBlock:^{
        @autoreleasepool {
            @try {
                serve(accelerator, device);
            } @catch (NSException *exception) {
                fprintf(stderr, "NAM scanout exception: %s\n", exception.reason.UTF8String);
            }
        }
    }];
}

}  // namespace windowscanout
