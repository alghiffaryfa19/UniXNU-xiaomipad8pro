// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host-test mock: OSBoolean.
#pragma once
#include <libkern/c++/OSMetaClass.h>

class OSBoolean : public OSObject {
 public:
  bool isTrue() const;
};
