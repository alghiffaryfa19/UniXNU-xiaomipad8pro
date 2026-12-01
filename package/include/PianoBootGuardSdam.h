// SPDX-License-Identifier: GPL-2.0-or-later
// The macOS side of piano's pre-XNU anti-bootloop guard (SDAM 0x7100[0x4A]):
//   - read-only observer read for the A0 survey and diagnostics (`machdep.piano_bootguard_sdam`)
//   - gated healthy-boot disarm (`piano-bootguard-clear=1` / `machdep.piano_bootguard_clear`) that
//     writes 0x00 through the EE-0 owner channel ONLY when piano_bootguard_ours(old) is true and
//     reads it back. Foreign bytes are never overwritten.
// Portable header: kext glue (PianoDwc3) supplies the channel lambdas;
// package/PianoDwc3/tests/bootguard_sdam_host.cpp drives it against an arbiter + SDAM model.
#ifndef PIANO_BOOTGUARD_SDAM_KEXT_H
#define PIANO_BOOTGUARD_SDAM_KEXT_H
#include <stdint.h>
#include "PianoSpmi.h"
#include "../../firmware/selector/bootguard_sdam.h"

namespace pianobootguard {

constexpr uint16_t kSdamPpid = PIANO_BOOTGUARD_PPID;
constexpr uint8_t kGuardOffset = PIANO_BOOTGUARD_OFFSET;

enum class Status : int8_t {
  ok = 0,
  unchanged = 1,      // already 0x00: nothing written
  readFailed = -1,
  notOurs = -2,       // foreign byte in 0x4A: never written
  writeDisabled = -3, // piano-bootguard-clear is not 1
  notOwner = -4,      // SDAM APID is not owned by EE 0
  writeFailed = -5,
  readBackMismatch = -6,
};

inline const char *statusName(Status s)
{
  switch (s) {
    case Status::ok: return "ok";
    case Status::unchanged: return "unchanged";
    case Status::readFailed: return "read failed";
    case Status::notOurs: return "not ours";
    case Status::writeDisabled: return "writes disabled (piano-bootguard-clear=0)";
    case Status::notOwner: return "SDAM APID not owned by EE 0";
    case Status::writeFailed: return "write failed";
    case Status::readBackMismatch: return "read back mismatch";
  }
  return "?";
}

struct Outcome {
  Status status = Status::readFailed;
  uint8_t before = 0, after = 0;
};

// Strictly read-only observer read of SDAM 0x7100[0x4A]. Never touches the owner channel.
template <class ObsRd, class ObsWr, class Delay>
bool readByte(ObsRd &&obsRd, ObsWr &&obsWr, Delay &&delayUs, uint8_t *out)
{
  return pianospmi::read(obsRd, obsWr, delayUs, kGuardOffset, out, 1) == pianospmi::Result::ok;
}

// Clear SDAM 0x7100[0x4A] to 0x00 on a healthy boot.
// Refuses before any owner-channel store if allowWrite is false, the current byte is foreign,
// the byte is already 0x00, or the SDAM APID is not owned by EE 0.
template <class ObsRd, class ObsWr, class ChnRd, class ChnWr, class Delay>
Outcome clear(ObsRd &&obsRd, ObsWr &&obsWr, ChnRd &&chnRd, ChnWr &&chnWr, Delay &&delayUs, bool ownerEe0, bool allowWrite)
{
  Outcome o;
  uint8_t v = 0;
  if (!allowWrite) { o.status = Status::writeDisabled; return o; }
  if (pianospmi::readStable(obsRd, obsWr, delayUs, kGuardOffset, &v, 1) != pianospmi::Result::ok) return o;
  o.before = o.after = v;
  unsigned nv = 0;
  if (piano_bootguard_clear_value(v, &nv) != 0) { o.status = Status::notOurs; return o; }
  if (nv == v) { o.status = Status::unchanged; return o; }
  if (!ownerEe0) { o.status = Status::notOwner; return o; }
  const uint8_t w = uint8_t(nv);
  if (pianospmi::write(chnRd, chnWr, delayUs, kGuardOffset, &w, 1) != pianospmi::Result::ok) { o.status = Status::writeFailed; return o; }
  uint8_t back = 0;
  if (pianospmi::read(obsRd, obsWr, delayUs, kGuardOffset, &back, 1) != pianospmi::Result::ok) { o.status = Status::readFailed; return o; }
  o.after = back;
  o.status = back == w ? Status::ok : Status::readBackMismatch;
  return o;
}

}  // namespace pianobootguard
#endif
