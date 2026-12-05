// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <stdint.h>

namespace pianothermal::cpuBus {

struct Status {
  uint32_t ready, requestedKBps, appliedKBps, changes, failures, parkFailures;
  int32_t error;
};

void start();
void request(uint32_t peakKBps);
void park();
void resume();
Status status();

}  // namespace pianothermal::cpuBus
