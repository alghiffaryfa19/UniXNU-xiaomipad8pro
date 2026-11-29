// SPDX-License-Identifier: BSD-2-Clause-Patent
// ASPM L1 on PCIe0 at run time (2026-11-29): the root port and the WCN7860 may enter the link's L1 state while nothing crosses
// it. Off unless asked: piano-wifi-aspm=1 at boot, or the root-only sysctl machdep.piano_wifi_aspm (0 or 1) while level 8 runs;
// machdep.piano_wifi_aspm_state reads what both ends hold and how often the root port's LTSSM was seen in L1.
//
// Why: level 3 brings the link up with ASPM control 0 on both ends (the reset value), so the link stays in L0 for the whole boot
// although PARF already lets the controller enter L1 (WifiBringup.h: PARF_PM_CTRL REQ_NOT_ENTR_L1 cleared). The host this chip
// family was written for enables ASPM after the firmware is up (its download runs with ASPM off), and the SoC's own PCIe host
// enables every link state the two ends support; L0s is left off here, as that host leaves it off on these controllers. L1
// substates (CLKREQ#, LTR, T_POWER_ON) are not touched: a later step.
//
// Facts used (PCI Express base specification, public): Link Capabilities (capability + 0x0c) bits 11:10 ASPM support, bit 11
// L1; Link Control (capability + 0x10, its low half; the high half is Link Status, whose bits 15:14 are write-1-to-clear and are
// therefore written as 0) bits 1:0 ASPM control, bit 1 L1 entry enabled. Enabling goes to the upstream component (the root port)
// first and then the downstream one (the endpoint); disabling the other way round. The DesignWare port logic's PORT_DEBUG0
// (0x728) bits 5:0 hold the LTSSM state, 0x11 L0 and 0x14 L1 idle; it is a register of the root port itself, so reading it
// does not wake the link.
#pragma once
#include <stdint.h>

namespace pianowifi {

constexpr uint32_t kAspmLinkCap = 0x0c, kAspmLinkCtl = 0x10;
constexpr uint32_t kAspmCapL1 = 1u << 11;
constexpr uint32_t kAspmCtlMask = 3u, kAspmCtlL1 = 2u;
constexpr uint32_t kAspmLtssmMask = 0x3f, kAspmLtssmL0 = 0x11, kAspmLtssmL1Idle = 0x14;

// The two ends' configuration spaces: the root port through DBI, the endpoint through the configuration window (iATU region 0).
struct AspmIo {
  void *ctx;
  uint32_t (*rootRead)(void *ctx, uint32_t off);
  void (*rootWrite)(void *ctx, uint32_t off, uint32_t value);
  uint32_t (*endpointRead)(void *ctx, uint32_t off);
  void (*endpointWrite)(void *ctx, uint32_t off, uint32_t value);
};

enum AspmOutcome : uint32_t { kAspmNone, kAspmOn, kAspmOff, kAspmUnsupported, kAspmFailed, kAspmNoLink };

inline const char *aspmOutcomeName(uint32_t o)
{
  switch (o) {
  case kAspmOn: return "on";
  case kAspmOff: return "off";
  case kAspmUnsupported: return "unsupported";
  case kAspmFailed: return "failed";
  case kAspmNoLink: return "no-link";
  default: return "none";
  }
}

struct AspmState {
  uint32_t applied = 0;    // 1 while both ends were last set to L1 entry enabled (this pass of the ladder)
  bool blocked = false;    // an enable after which the endpoint stopped answering: L1 stays off for the rest of the boot
  bool refused = false;    // the last request could not be served (unsupported, no link): not retried until it is withdrawn
  uint32_t last = kAspmNone, changes = 0, failures = 0;
  uint32_t rootCap = 0, endpointCap = 0, rootCtl = 0, endpointCtl = 0;   // the last reads: LNKCAP, LNKCTL (low half)
  uint64_t samples = 0, l1 = 0, l0 = 0, other = 0;                       // the root port's LTSSM while L1 was enabled
};

// The link control half-word with ASPM set to L1 only (or off), the status half written as 0.
inline uint32_t aspmCtlWord(uint32_t dword, bool l1)
{
  return (dword & 0xffffu & ~kAspmCtlMask) | (l1 ? kAspmCtlL1 : 0u);
}

// A new pass of the ladder: level 3 trained the link again from reset, so nothing of the previous pass holds. `blocked` stays.
inline void aspmNewPass(AspmState &s)
{
  s.applied = 0;
  s.refused = false;
  s.last = kAspmNone;
}

// Whether this turn should change anything: never while the wish is already met, and a request that was refused or blocked
// waits until it is withdrawn (a 0 clears `refused`; `blocked` holds for the boot).
inline bool aspmDue(AspmState &s, bool want)
{
  if (!want) s.refused = false;
  if (want == (s.applied != 0)) return false;
  if (want && (s.blocked || s.refused)) return false;
  return true;
}

// The end of level 8 (the chip is about to be stopped, or has died): the root port's own L1 enable cleared through DBI, which
// needs no answer from the endpoint; the endpoint's is reset with it at the next PERST#.
inline void aspmRootOff(AspmState &s, const AspmIo &io, uint32_t rootExp)
{
  if (!s.applied || !rootExp) return;
  const uint32_t dw = io.rootRead(io.ctx, rootExp + kAspmLinkCtl);
  io.rootWrite(io.ctx, rootExp + kAspmLinkCtl, aspmCtlWord(dw, false));
  s.rootCtl = io.rootRead(io.ctx, rootExp + kAspmLinkCtl) & 0xffffu;
  s.applied = 0;
}

// Brings both ends to `want`. rootExp / endpointExp: the PCI Express capability's offset in each configuration space;
// endpointId: what the endpoint's offset 0 read at level 3 (device << 16 | vendor).
inline uint32_t aspmApply(AspmState &s, const AspmIo &io, uint32_t rootExp, uint32_t endpointExp, uint32_t endpointId, bool want)
{
  if (!rootExp || !endpointExp || io.endpointRead(io.ctx, 0) != endpointId) {
    aspmRootOff(s, io, rootExp);   // an endpoint that no longer answers: at least the root port's half goes off
    s.applied = 0;
    if (want) s.refused = true;
    return s.last = kAspmNoLink;
  }
  s.rootCap = io.rootRead(io.ctx, rootExp + kAspmLinkCap);
  s.endpointCap = io.endpointRead(io.ctx, endpointExp + kAspmLinkCap);
  const uint32_t rootDw = io.rootRead(io.ctx, rootExp + kAspmLinkCtl), endpointDw = io.endpointRead(io.ctx, endpointExp + kAspmLinkCtl);
  s.rootCtl = rootDw & 0xffffu;
  s.endpointCtl = endpointDw & 0xffffu;
  if (want) {
    if (!(s.rootCap & kAspmCapL1) || !(s.endpointCap & kAspmCapL1)) {
      s.refused = true;
      return s.last = kAspmUnsupported;
    }
    io.rootWrite(io.ctx, rootExp + kAspmLinkCtl, aspmCtlWord(rootDw, true));
    io.endpointWrite(io.ctx, endpointExp + kAspmLinkCtl, aspmCtlWord(endpointDw, true));
    s.rootCtl = io.rootRead(io.ctx, rootExp + kAspmLinkCtl) & 0xffffu;
    const uint32_t id = io.endpointRead(io.ctx, 0);
    s.endpointCtl = io.endpointRead(io.ctx, endpointExp + kAspmLinkCtl) & 0xffffu;
    if (id == endpointId && (s.rootCtl & kAspmCtlMask) == kAspmCtlL1 && (s.endpointCtl & kAspmCtlMask) == kAspmCtlL1) {
      s.applied = 1;
      ++s.changes;
      return s.last = kAspmOn;
    }
    // Undo, the endpoint first (if it still answers), then the root port; the boot keeps L1 off.
    if (id == endpointId) io.endpointWrite(io.ctx, endpointExp + kAspmLinkCtl, aspmCtlWord(s.endpointCtl, false));
    io.rootWrite(io.ctx, rootExp + kAspmLinkCtl, aspmCtlWord(s.rootCtl, false));
    s.rootCtl = io.rootRead(io.ctx, rootExp + kAspmLinkCtl) & 0xffffu;
    if (id == endpointId) s.endpointCtl = io.endpointRead(io.ctx, endpointExp + kAspmLinkCtl) & 0xffffu;
    s.applied = 0;
    s.blocked = true;
    ++s.failures;
    return s.last = kAspmFailed;
  }
  io.endpointWrite(io.ctx, endpointExp + kAspmLinkCtl, aspmCtlWord(endpointDw, false));
  io.rootWrite(io.ctx, rootExp + kAspmLinkCtl, aspmCtlWord(rootDw, false));
  s.endpointCtl = io.endpointRead(io.ctx, endpointExp + kAspmLinkCtl) & 0xffffu;
  s.rootCtl = io.rootRead(io.ctx, rootExp + kAspmLinkCtl) & 0xffffu;
  s.applied = 0;
  ++s.changes;
  return s.last = kAspmOff;
}

// One look at the root port's LTSSM (PORT_DEBUG0) while L1 is enabled.
inline void aspmSample(AspmState &s, uint32_t portDebug0)
{
  const uint32_t st = portDebug0 & kAspmLtssmMask;
  ++s.samples;
  if (st == kAspmLtssmL1Idle) ++s.l1;
  else if (st == kAspmLtssmL0) ++s.l0;
  else ++s.other;
}

}  // namespace pianowifi
