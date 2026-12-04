#pragma once

// Image profiles preserve the installed boot line. Explicit boot arguments still take precedence.
namespace chargeimage {
struct Defaults {
  unsigned hv, qc, cp, cpAuto, mipps;
};
#if defined(PIANO_CHARGE_IMAGE_BUCK) && defined(PIANO_CHARGE_IMAGE_PUMP)
#error Select a single charging profile
#elif defined(PIANO_CHARGE_IMAGE_BUCK)
constexpr Defaults defaults = {1, 1, 0, 0, 0};
#elif defined(PIANO_CHARGE_IMAGE_PUMP)
constexpr Defaults defaults = {2, 0, 1, 1, 1};
#else
// Governed defaults: piano-power-hv, piano-power-qc, piano-power-cp, piano-power-cp-auto, piano-power-mipps.
constexpr Defaults defaults = {1, 1, 0, 0, 1}; // standard
#endif
} // namespace chargeimage
