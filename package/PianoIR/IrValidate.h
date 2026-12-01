// SPDX-License-Identifier: BSD-2-Clause-Patent
// PianoIR's portable argument validation and gate (C++ header: the kext's transmit and the host tests share it; no I/O here).
// The gate: the kext is inert unless the boot argument piano-ir is >= 1; only level 1 exists (a bigger level clamps to 1, the
// kext notes it). irTransmitDecision is the gate's answer before any bus action: -ENODEV when closed.
// The transmit's bounds (documented here): count odd, 1..1024, first and last entry pulses, every duration strictly between
// 0 and 500000 us (kMaxDurationUs of IrWave.h), carrier 30000..56000 Hz with 0 = the default 38000, duty 1..99 % with 0 = the
// default 40, and the high share strictly between 0 and the carrier period (duty 1 gives 0 high samples at every legal carrier,
// so it is rejected too). Every refusal is -EINVAL, errno-style.
#ifndef PIANO_IR_VALIDATE_H
#define PIANO_IR_VALIDATE_H
#ifdef __cplusplus
extern "C" {
#endif
#include "GeniSpi.h"   // only the GENI_ERR_* macros (the header itself does no I/O); C linkage so the kext binds GeniSpi.c's C objects
#ifdef __cplusplus
}
#endif
#include "IrWave.h"
#include "PianoIrMsg.h"

namespace pianoir {

// The boot-argument gate: piano-ir >= 1 opens it (the only level is 1; a larger one clamps to 1).
inline bool irGateOpen(uint64_t level) { return level >= 1u; }
inline uint32_t irLevelClamped(uint64_t level) { return level > 1u ? 1u : uint32_t(level); }

// What a transmit does when the gate is shut: -ENODEV before any bus action.
inline int irTransmitDecision(uint64_t level) { return irGateOpen(level) ? kErrOk : kErrNodev; }

// The FIFO transfer's bounded wait, in microseconds (GeniSpi's poll_limit, which counts polls): the FIFO path spins
// every poll (about 1 us: one register read plus IODelay), so the limit is twice the segment's time on the wire (8-bit
// words at kSampleHz) plus a fixed 100 ms margin. One send is at most kMaxSegments segments, so a wedged FIFO holds the
// caller for at most kMaxSegments * this - bounded far under the boot-guard watchdog window (never a reset; the
// transfer returns -ETIMEDOUT and the engine is cancelled/aborted). host-checks/20261201-pianoir/TX-RESET.md.
inline unsigned irFifoPollLimitUs(uint32_t bytes)
{
  const uint64_t wireUs = uint64_t(bytes) * 8ull * 1000000ull / kSampleHz;
  return unsigned(100000u + 2u * wireUs);
}

// Checks one PianoIrTxIn (defaults applied: *carrier/*duty get the effective values). 0 or -EINVAL.
inline int irCheckTxIn(const PianoIrTxIn *in, uint32_t *carrierHz, uint32_t *dutyPct)
{
  if (!in || !carrierHz || !dutyPct) return kErrInval;
  if (in->reserved) return kErrInval;
  uint32_t carrier = in->carrierHz ? in->carrierHz : kCarrierDefaultHz;
  uint32_t duty = in->dutyPct ? in->dutyPct : kDutyDefault;
  if (carrier < kCarrierMinHz || carrier > kCarrierMaxHz) return kErrInval;
  if (duty < kDutyMin || duty > kDutyMax) return kErrInval;
  if (!in->count || in->count > kMaxDurations || (in->count & 1u) == 0u) return kErrInval;
  const uint32_t period = carrierPeriod(carrier), high = highSamples(period, duty);
  if (!high || high >= period) return kErrInval;   // strictly 0 < high < period
  for (uint32_t i = 0; i < in->count; ++i)
    if (!in->durationsUs[i] || in->durationsUs[i] > kMaxDurationUs) return kErrInval;
  *carrierHz = carrier;
  *dutyPct = duty;
  return kErrOk;
}

// The engine's error codes (GENI_ERR_*) mapped to the errno-style results PianoIrTxOut.err carries.
inline int irErrnoFromGeni(int rc)
{
  switch (rc) {
    case 0: return kErrOk;
    case GENI_ERR_PARAM: return kErrInval;
    case GENI_ERR_NODEV: return kErrNodev;
    case GENI_ERR_PROTO: return kErrIo;
    case GENI_ERR_TIMEOUT: return kErrTimeout;
    case GENI_ERR_IO: return kErrIo;
    case GENI_ERR_NOTSUP: return kErrIo;
    case GENI_ERR_CANCELLED: return kErrIo;
    default: return kErrIo;
  }
}

}  // namespace pianoir
#endif
