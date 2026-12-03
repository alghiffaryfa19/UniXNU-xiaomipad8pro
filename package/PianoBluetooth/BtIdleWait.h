// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef PIANO_BT_IDLE_WAIT_H
#define PIANO_BT_IDLE_WAIT_H

#include <stdint.h>

namespace pianobt {

enum class IdleWait { poll, host, probe, uart };
constexpr uint32_t kRxWakeProbeMs = 50;

// A detached tty cannot consume controller data. Its open (or recovery) kicks
// the worker. An attached tty also needs a wake source for unsolicited HCI RX.
inline IdleWait idleWait(bool dark, bool ready, bool busy, bool attached, bool irq, bool proved)
{
  if (!dark || !ready || busy) return IdleWait::poll;
  if (!attached) return IdleWait::host;
  if (!irq) return IdleWait::poll;
  return proved ? IdleWait::uart : IdleWait::probe;
}

} // namespace pianobt
#endif
