// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "GopGpuHandoff.h"

class IOMemoryDescriptor;
class IOMemoryMap;
class IOInterruptEventSource;
class OSObject;

namespace gopgpu {

struct Frame {
    OSObject *surface;
    IOMemoryDescriptor *memory;
    uint64_t offset, bytes, stride;
    uint32_t width, height, format;
};

bool activate(IOMemoryMap *, const NGPMode &, IOInterruptEventSource *repair);
void deactivate(IOMemoryMap *);
Result present(IOMemoryMap *, const Frame &);
void countFallback(IOMemoryMap *, Result);
bool needsRepair(IOMemoryMap *, bool consume);

} // namespace gopgpu
