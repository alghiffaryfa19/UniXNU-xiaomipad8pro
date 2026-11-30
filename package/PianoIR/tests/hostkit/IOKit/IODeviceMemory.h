// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host-test mock of IODeviceMemory.h: withRange() hands out a zero-filled host buffer; map() returns an
// IOMemoryMap over it (the mocked map: mapRegion on the host reads and writes real memory through it).
#pragma once
#include <IOKit/IOLib.h>

class IOMemoryMap : public OSObject {
 public:
  virtual uint64_t getVirtualAddress();
};

class IODeviceMemory : public OSObject {
 public:
  static IODeviceMemory *withRange(uint64_t physicalAddress, uint64_t length);
  virtual IOMemoryMap *map(IOOptionBits options);
};
