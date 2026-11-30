// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host-test mock of IOMessage.h: the power message constants (unused values on the host).
#pragma once
#include <libkern/c++/OSMetaClass.h>

enum : UInt32 {
  kIOMessageSystemWillSleep = 0xe0,
  kIOMessageSystemHasPoweredOn = 0xe4,
  kIOMessageCanSystemSleep = 0xe5,
  kIOMessageSystemWillNotSleep = 0xe9,
  kIOMessageServicePropertyChange = 0x73,
};
