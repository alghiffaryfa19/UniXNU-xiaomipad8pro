// SPDX-License-Identifier: GPL-2.0-or-later
// Host-test mock: OSBoolean.
#pragma once
#include <libkern/c++/OSMetaClass.h>

class OSBoolean : public OSObject {
 public:
  bool isTrue() const;
};
