// SPDX-License-Identifier: GPL-2.0-or-later
// Host-test mock of IOLib.h: IOLog, the delays, the data allocations (definitions in the host test TU).
#pragma once
#include <libkern/c++/OSMetaClass.h>
#include <IOKit/IOLocks.h>

void IOLog(const char *format, ...) __attribute__((format(printf, 1, 2)));
void IODelay(unsigned microseconds);
void IOSleep(unsigned milliseconds);
void *IOMallocData(size_t bytes);
void IOFreeData(void *, size_t);

enum : IOOptionBits {
  kIOMapAnywhere = 1,
  kIOMapInhibitCache = 8,
  kIOMapWriteCombineCache = 0x18,
  kIODirectionNone = 0,
  kIODirectionIn = 2,
  kIODirectionOut = 1,
  kIODirectionInOut = 3,
  kIOMemoryPhysicallyContiguous = 0x40000,
  kIOMemoryMapperNone = 0x10000000,
};
