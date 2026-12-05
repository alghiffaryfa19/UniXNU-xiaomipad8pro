// SPDX-License-Identifier: MIT
#pragma once
#ifndef ADRENO830_HOST_TEST
#include <IOKit/IOKitKeys.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOLib.h>
#include <string.h>
#endif

extern "C" void proc_selfname(char *, int);
extern uint32_t nativeAdrenoSurfaceEnabled;

class PianoGLSurfaceClient : public IOUserClient {
    OSDeclareDefaultStructors(PianoGLSurfaceClient)
    struct IDMode { uint32_t sid, mode; };
    struct Shape { uint32_t planeCount; int16_t x, y, w, h; };
    static_assert(sizeof(IDMode) == 8 && sizeof(Shape) == 12);

    // Single-thread external methods serialize these per-connection wire records.
    IDMode id_{};
    Shape shape_{};
    bool receivedShape_{};

    static void noteUnsupported(uint32_t selector)
    {
        // All IOAccel selectors, plus the entire low byte, have dedicated bits.
        // Reserve independent slots for probes outside that range. No per-call allocation.
        static uint32_t seen[8], extended[256];
        if (selector < 256) {
            uint32_t mask = 1u << (selector % 32);
            if (__atomic_fetch_or(&seen[selector / 32], mask, __ATOMIC_RELAXED) & mask) return;
        } else {
            bool first = false;
            for (auto &slot : extended) {
                uint32_t empty = 0;
                if (__atomic_compare_exchange_n(&slot, &empty, selector, false, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
                    first = true;
                    break;
                }
                if (empty == selector) return;
            }
            if (!first) {
                static bool reported;
                if (!__atomic_exchange_n(&reported, true, __ATOMIC_RELAXED)) {
                    char name[20]{};
                    proc_selfname(name, sizeof(name));
                    IOLog("PianoA830 GL surface: extended selector log full at selector=%u task=%s\n", selector, name);
                }
                return;
            }
        }
        char name[20]{};
        proc_selfname(name, sizeof(name));
        IOLog("PianoA830 GL surface: unsupported selector=%u task=%s\n", selector, name);
    }

public:
    static constexpr uint32_t openType = 0x20;

    static bool handles(uint32_t type)
    {
        return type == openType && __atomic_load_n(&nativeAdrenoSurfaceEnabled, __ATOMIC_RELAXED) == 1;
    }

    static IOReturn open(IOService *provider, task_t task, void *securityID,
                         OSDictionary *properties, IOUserClient **handler)
    {
        if (!provider || !task) return kIOReturnBadArgument;
        auto *client = new PianoGLSurfaceClient;
        if (!client) return kIOReturnNoMemory;
        if (!client->initWithTask(task, securityID, openType, properties) ||
            !client->setProperty(kIOUserClientDefaultLockingKey, kOSBooleanTrue) ||
            !client->setProperty(kIOUserClientDefaultLockingSingleThreadExternalMethodKey, kOSBooleanTrue) ||
            !client->attach(provider)) {
            client->release();
            return kIOReturnNoResources;
        }
        if (!client->start(provider)) {
            client->detach(provider);
            client->release();
            return kIOReturnNoResources;
        }
        *handler = client;
        return kIOReturnSuccess;
    }

    IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *a,
                            IOExternalMethodDispatch *, OSObject *, void *) APPLE_KEXT_OVERRIDE
    {
        if (selector != 7 && selector != 9) {
            noteUnsupported(selector);
            return kIOReturnUnsupported;
        }
        if (isInactive()) return kIOReturnNotReady;
        if (!a || a->structureInputDescriptor || a->scalarOutputCount ||
            a->structureOutputSize || a->structureOutputDescriptor || a->structureVariableOutputData ||
            a->asyncWakePort) return kIOReturnBadArgument;

        if (selector == 7) {
            IDMode id;
            if (!a->scalarInputCount) {
                if (!a->structureInput || a->structureInputSize != sizeof(id)) return kIOReturnBadArgument;
                memcpy(&id, a->structureInput, sizeof(id));
            } else {
                // 27.3 IOAccelCreateSurface calls IOConnectCallScalarMethod with two zero-extended u32s.
                if (a->structureInputSize || a->scalarInputCount != 2 || !a->scalarInput ||
                    a->scalarInput[0] > UINT32_MAX || a->scalarInput[1] > UINT32_MAX) return kIOReturnBadArgument;
                id = {uint32_t(a->scalarInput[0]), uint32_t(a->scalarInput[1])};
            }
            if (!(id.mode & 0x4000)) return kIOReturnBadArgument;
            if (!id_.mode) IOLog("PianoA830 GL surface: SetIDMode sid=%u mode=%#x\n", id.sid, id.mode);
            id_ = id;
        } else {
            if (a->scalarInputCount != 2 || !a->scalarInput || !a->structureInput || a->structureInputSize != sizeof(Shape) ||
                a->scalarInput[0] != 2 || a->scalarInput[1] != 0) return kIOReturnBadArgument;
            Shape shape;
            memcpy(&shape, a->structureInput, sizeof(shape));
            if (shape.planeCount || shape.w < 0 || shape.h < 0) return kIOReturnBadArgument;
            shape_ = shape;
            if (!receivedShape_) {
                IOLog("PianoA830 GL surface: SetShape sid=%u bounds=%d,%d,%d,%d\n",
                      id_.sid, shape_.x, shape_.y, shape_.w, shape_.h);
                receivedShape_ = true;
            }
        }
        return kIOReturnSuccess;
    }

    IOReturn clientClose() APPLE_KEXT_OVERRIDE
    {
        if (!isInactive()) terminate();
        return kIOReturnSuccess;
    }
};
