// SPDX-License-Identifier: BSD-2-Clause-Patent
// PianoThermal B6's hook (PianoThermalAdc.cpp): the three calls PianoThermal.cpp makes. docs/drivers/thermal.md section 12.
#ifndef PIANO_THERMAL_ADC_HOOK_H
#define PIANO_THERMAL_ADC_HOOK_H
#include <stdint.h>

class IOService;
namespace pianothermal::perf { struct Skin; }

namespace pianothermal::adc {
// piano-thermal-adc (absent 1, the board thermistors (c17.2 governance); an explicit 0 off; 2 the same with every round's raw codes).
uint32_t hookLevel();
// The stock virtual skin sensor's five inputs (Perf.h kSkinChannel order) from the last round, milli-C, each with its bit in
// validMask when its channel is valid and at most three periods old. Returns the virtual reading and its validity.
perf::Skin hookSkin(int32_t milliC[5], uint32_t &validMask);
// Starts the ADC thread (level >= 1): its first round after delayS, then every piano-thermal-adc-s (absent 5 s, clamped 5..3600);
// svc gets the IORegistry properties.
void hookStart(IOService *svc, uint32_t level, uint32_t delayS);
// callPlatformFunction("piano-thermal-board-temps", param1 = struct piano_board_temps *): true when filled.
bool hookBoardTemps(void *param1);
bool hookGpuTemps(void *param1);
// callPlatformFunction("piano-thermal-cpu-mhz", param1 = uint32_t *): the busiest CPU cluster's MHz now (gpu-votes-follow,
// PianoThermal.cpp cpuMhzNow). // callPlatformFunction("piano-thermal-skin-temps", param1 = struct piano_skin_temps *): true when filled (gpu/fullopp1); skinPolicy
// (machdep.piano_cpufreq_skin_policy, 1 the hardware safety envelope) goes into a version-2 structure.
bool hookSkinTemps(void *param1, uint32_t skinPolicy);
}  // namespace pianothermal::adc
#endif
