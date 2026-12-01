// SPDX-License-Identifier: GPL-2.0-or-later
// ABI 2 admission to the one live pipeline. Both sensors pass through the same CSID/TFE path, SMMU window, DMA lease and
// camera thread, so one live session exists at a time (PianoCameraABI.h). What a Start does when another connection owns it:
//
// Newest client wins. Apple's AVCaptureSession is interrupted when another client takes its device, and Android's
// CameraService evicts an older client whose camera conflicts with a new open of the same priority. Here a Start from a fresh
// connection while another connection's live session runs (or its Stop callers are still leaving) ends that session with the
// same cancellation Stop uses, waits (bounded) for its worker to finish the ordered stop and power-down, and then starts.
// The old connection's reader sees its Wait end and its stream stops; a later Stop of it answers kIOReturnNotOpen.
// A Start never preempts an ABI 1 capture, a suspended or unsafe camera, or a session that replaced the one it waited for,
// and a connection still starts at most once.
//
// Why: a browser camera switch opens the new device before it stops the old track, and the CMIO provider serializes every
// client call on one queue, so the old stream's Stop cannot arrive while the new Start waits; an immediate Busy left the
// new camera dead (pad1 2026-12-01 09:33-09:35, five `abi2-start result=0xe00002d5`).
#pragma once
#include "CameraRing.h"

namespace pianocamera {

// The handover's budget: LiveStop's own 4 s for the worker, plus margin for a Stop caller that is still leaving.
constexpr unsigned kLiveHandoverMs = 4500;

enum class LiveAdmit { start, handover, refuse };

// The refusal state, read under the service lock.
struct LiveGate {
  bool closed;          // this connection was closed
  bool owned;           // this connection already started (it starts at most once)
  bool requestPending;  // an ABI 1 capture is queued or running
  bool serving;         // the camera thread serves level 5
  bool suspended;       // system sleep
  bool unsafe;          // a teardown left the hardware unsafe (latched until reboot)
  bool superseded;      // another Start took the pipeline while this one waited
};

inline LiveAdmit admitLive(const LiveGate &g, const LiveRing &ring)
{
  if (g.closed || g.owned || g.requestPending || !g.serving || g.suspended || g.unsafe || g.superseded)
    return LiveAdmit::refuse;
  return ring.busy() ? LiveAdmit::handover : LiveAdmit::start;
}

// The handover's wait, entered with the service lock held after the old session was cancelled. sleep() releases the lock
// until a wakeup on the live status or the deadline and returns false at the deadline; gate() reads the refusal state under
// the lock. True once the ring is free and the Start may go on; false when it became refusable or the deadline passed with
// the old session still in the ring. The caller's ordinary arbitration then decides (and logs) with the lock held.
template <class Sleep, class Gate> bool awaitLiveIdle(const LiveRing &ring, Sleep &&sleep, Gate &&gate)
{
  for (;;) {
    const LiveAdmit admit = admitLive(gate(), ring);
    if (admit != LiveAdmit::handover) return admit == LiveAdmit::start;
    if (!sleep()) return admitLive(gate(), ring) == LiveAdmit::start;
  }
}

}  // namespace pianocamera
