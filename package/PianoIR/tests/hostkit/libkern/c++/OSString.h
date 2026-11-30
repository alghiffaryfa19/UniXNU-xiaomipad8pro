// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host-test mock: OSString/OSNumber declarations (the kext TU only passes them through).
#pragma once
#include <libkern/c++/OSMetaClass.h>

class OSString : public OSObject {
 public:
  static OSString *withCString(const char *);
  bool isEqualTo(const char *) const;
};

class OSNumber : public OSObject {};
