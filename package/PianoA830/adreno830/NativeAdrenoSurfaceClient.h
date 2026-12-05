// SPDX-License-Identifier: MIT
#pragma once
#ifndef ADRENO830_HOST_TEST
#include <IOKit/IOKitKeys.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOLib.h>
#include <kern/task.h>
#include <string.h>
#endif

extern "C" void proc_selfname(char *, int);
extern uint32_t nativeAdrenoSurfaceEnabled;

class PianoGLSurfaceClient : public IOUserClient {
    OSDeclareDefaultStructors(PianoGLSurfaceClient)

    struct IDMode { uint32_t sid, mode; };
    struct Bounds { int16_t x, y, w, h; };
    struct Region { uint32_t rectCount; Bounds bounds; };
    static_assert(sizeof(IDMode) == 8 && sizeof(Bounds) == 8 && sizeof(Region) == 12);

    struct Entry {
        task_t task;
        uint32_t sid, width, height, flags, accelRefs;
        uint64_t drawableMode, generation;
        const PianoGLSurfaceClient *broker;
        OSObject *buffers[2];
    };
    static constexpr unsigned maxSurfaces = 64, maxPerTask = 16;
    static IOLock *lock_;
    static Entry surfaces_[maxSurfaces];
    static uint64_t nextGeneration_;
    static Entry *findLocked(task_t task, uint32_t sid, bool create = false);
    static void retireIfUnused(Entry &entry);
    static void clearRegistration(Entry &entry, OSObject **drop);

    // The task reference lives until free. The table lock guards all other connection state.
    task_t task_{};
    uint32_t sid_{};
    bool closed_{}, shapeLogged_{}, controlLogged_{}, registerLogged_{}, unregisterLogged_{};

    bool closeState();
    IOReturn setIDMode(IDMode id);
    IOReturn setShape(const Bounds &bounds);
    IOReturn control(uint32_t operation, uint32_t index, uint64_t &result);
    IOReturn query(uint32_t sid, uint64_t *output);
    IOReturn registerPorts(uint32_t sid, mach_port_name_t first, mach_port_name_t second,
                           uint64_t mode, uint64_t &generation);
    IOReturn unregisterPorts(uint32_t sid, uint64_t generation);
    static void noteUnsupported(uint32_t selector);

public:
    static void prepareBroker();
    static bool handles(uint32_t type);
    static IOReturn open(IOService *provider, task_t task, void *securityID, uint32_t type,
                         OSDictionary *properties, IOUserClient **handler);
    IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *arguments,
                            IOExternalMethodDispatch *, OSObject *, void *) APPLE_KEXT_OVERRIDE;
    IOReturn clientClose() APPLE_KEXT_OVERRIDE;
    void free() APPLE_KEXT_OVERRIDE;
};
