// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host-test mock of IOKit/IOPlatformExpert.h: the platform expert device probe() dynamic-casts against.
#pragma once
#include <IOKit/IOService.h>

class IOPlatformExpertDevice : public IOService {};
