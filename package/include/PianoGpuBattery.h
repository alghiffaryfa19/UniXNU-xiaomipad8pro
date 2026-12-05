// SPDX-License-Identifier: GPL-2.0-or-later
// Pack-temperature GPU guard shared by PianoThermal (rung owner) and PianoA830 (ceiling).
#pragma once
#include <stdint.h>

namespace pianogpu {
// Diagnostic holder ID outside the four public ceiling slots (4 means no holder).
constexpr unsigned kCeilingPack = 5;
struct PackBand { int32_t on, off; uint8_t level; };
constexpr PackBand packBands[] = {{50000,48000,13},{52000,50000,11},{54000,52000,9},{56000,54000,7},{58000,56000,3}};
constexpr unsigned packBandsCount = sizeof(packBands) / sizeof(packBands[0]);
constexpr uint8_t packLevel(unsigned rung) { return rung ? packBands[rung - 1].level : 14; }

struct PackLadder {
  uint8_t rung = 0;
  unsigned activeRung(bool enabled) const { return enabled ? rung : 0; }
  void update(bool valid, int32_t milliC) {
    if (!valid) return;  // a missing reading cannot clear a hot rung
    while (rung < packBandsCount && milliC >= packBands[rung].on) ++rung;
    while (rung && milliC < packBands[rung - 1].off) --rung;
  }
};

// piano-gpu-power-state param4: CPU heat in the original low two bits, GPU rung above it.
constexpr unsigned packReport(unsigned heat, unsigned rung) { return heat | (rung << 2); }
constexpr bool packReportValid(uintptr_t report) { return (report >> 2) <= packBandsCount; }
}  // namespace pianogpu
