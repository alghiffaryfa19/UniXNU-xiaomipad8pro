// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host-test mock of IOBufferMemoryDescriptor.h: a zero-filled allocation behind the descriptor interface.
#pragma once
#include <IOKit/IOService.h>
#include <IOKit/IODeviceMemory.h>

class IOBufferMemoryDescriptor : public OSObject {
 public:
  static IOBufferMemoryDescriptor *inTaskWithOptions(task_t task, IOOptionBits options, IOByteCount length,
                                                     IOByteCount alignment = 0);
  virtual uint64_t getPhysicalSegment(IOByteCount offset, IOByteCount *length, IOOptionBits options);
  virtual void *getBytesNoCopy();
};
