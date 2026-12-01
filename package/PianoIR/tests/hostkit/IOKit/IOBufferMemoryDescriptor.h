// SPDX-License-Identifier: GPL-2.0-or-later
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
  // The write-combine CPU mapping of the block (the GPI lane's second mapping); defined/overridden in the host test TU.
  virtual IOMemoryMap *createMappingInTask(task_t task, IOOptionBits options, IOOptionBits mapType = kIOMapAnywhere,
                                           uint64_t offset = 0, uint64_t length = 0);
};
