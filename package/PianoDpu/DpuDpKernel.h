// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <IOKit/IOTypes.h>
#include "DpuDpScanout.h"

class OSObject;

namespace pianodpu {
namespace dp {

// Callbacks are borrowed up to disconnect acknowledgement. The port
// service serializes link reconfiguration with scanout mutations.
struct Source {
  void *context;
  bool (*current)(void *, uint64_t);
  bool (*configure)(void *, uint32_t, const pianodp::DpMsaTu &);
  bool (*video)(void *);
  bool (*idle)(void *);
  bool (*unconfigure)(void *);
};

bool startDpScanout(bool fixedPanel);
void dpPanelReady();
IOReturn dpDmaHealth(bool wait);
bool mapDpDma(unsigned slot, uint32_t bytes, void *&pixels);
bool retireDpDma(bool fetchRetired);
void cleanDpDma(const void *, size_t);
IOReturn dpScanoutRequest(void *request, const void *connection, const void *sourceOrPixels, OSObject *owner);

}  // namespace dp
}  // namespace pianodpu
