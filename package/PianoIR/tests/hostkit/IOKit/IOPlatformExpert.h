// SPDX-License-Identifier: GPL-2.0-or-later
// Host-test mock of IOKit/IOPlatformExpert.h: the platform expert device probe() dynamic-casts against.
#pragma once
#include <IOKit/IOService.h>

class IOPlatformExpertDevice : public IOService {};
