// SPDX-License-Identifier: GPL-2.0-or-later
// One VRM transaction on the application processor's RSC (apps DRV-2) for a camera rail: an idle ACTIVE TCS (2, 1, then 0), its
// commands (message id "write, response required", address, data), WAIT_FOR_CMPL and CMD_ENABLE for them, its IRQ enable bit, the
// trigger, completion polled every 1 ms for at most 100 ms: only the TCS's own IRQ_STATUS bit decides it (PianoRpmhIrqOnly.h, the
// Linux rpmh-rsc rule; piano-rpmh-irq-only=0, read once at start, keeps the old OR with every command's CMD_STATUS completed), then
// the TCS reclaimed. A TCS that did not complete is left as it is and never used again. The caller holds the DRV-2 lock (PianoA830's
// sm8750_rpmh_drv2_owner) around it, as every other user does.
// K11 #7 (PianoRscIrq.h): when the RscIo carries the shared TCS-done line's callbacks (PianoCamera.cpp wires them;
// piano-rsc-irq, default 1), the wait between the polls sits on its wake word in 10 ms slices instead of the 1 ms sleeps;
// 3 completions nobody woke us for (Rsc's guard) send the sleeps back for the boot. The host tests leave the callbacks
// null: the sleeps, unchanged.
// package/PianoBluetooth/BtRpmh.h of this repository (UPSTREAM has its sha256) with the namespace and the command type changed
// (CameraPower.h's VrmCmd for PianoWcnRails.h's PianoWcnVrmCmd); the sequence is unchanged (PianoWifi's vrmLocked and PianoKeyboard's
// voteLocked are the same). The register layout is package/PianoKeyboard/CmdDb.h's (included, not copied). Level 3 split it in two:
// rpmhSend takes each command with its full address (the shared multimedia votes: an ARC's and a BCM's in one TCS), vrmSend adds a
// VRM resource's base to its registers and calls it; the register sequence is the same.
#pragma once
#include <stdint.h>
#include "CmdDb.h"
#include "CameraPower.h"
#include "PianoRpmhIrqOnly.h"
#include "PianoRscIrq.h"

namespace pianocamera {

using pianokeyboard::RscLayout;

constexpr uint32_t kAmcEnable = 1u << 16, kAmcTrigger = 1u << 24, kMsgidWriteResp = 8u | 1u << 8 | 1u << 16, kCmdCompleted = 1u << 16;
constexpr unsigned kTcsPollMs = 100;

// Offsets are from the DRV's TCS block (DRV-2 + 0xd00); the DRV id is read once by the owner (DRV-2 + 0) for the layout.
struct RscIo {
  void *ctx = nullptr;
  uint32_t (*rd)(void *ctx, uint32_t off) = nullptr;
  void (*wr)(void *ctx, uint32_t off, uint32_t value) = nullptr;
  void (*sleepMs)(void *ctx, unsigned ms) = nullptr;
  // The shared TCS-done line (PianoRscIrq.h, K11 #7), null without it: the wake word's value and one wait of up to ms.
  uint32_t (*wakeNow)(void *ctx) = nullptr;
  int (*wakeWait)(void *ctx, uint32_t seen, unsigned ms) = nullptr;
  int (*wakeLive)(void *ctx) = nullptr;
  bool (*arm)(void *ctx, uint32_t bit) = nullptr;
  void (*disarm)(void *ctx) = nullptr;
  void (*finish)(void *ctx, uint32_t completed) = nullptr;
};

struct Rsc {
  RscLayout layout{};
  bool stuck[3] = {false, false, false};
  uint32_t irqOnly = 1;   // piano-rpmh-irq-only (PianoRpmhIrqOnly.h), read once at start: 0 keeps the old completion rule
  uint32_t rscIrq = 1;    // piano-rsc-irq (PianoRscIrq.h), read once at start: 0 keeps the 1 ms sleeps between the polls
  PianoRscGuard guard = {};   // completions nobody woke us for (3 in a row: the sleeps from then on)
};

struct VrmResult {
  int tcs = -1;
  bool done = false;
  unsigned waited = 0;
  uint32_t irq = 0;   // the IRQ_STATUS word at the last poll (the timeout log's irq_status)
  uint32_t status[3] = {0, 0, 0};
};

// One command at its full RPMh address (an ARC's or a BCM's: level 3's shared multimedia votes, PianoMmVotes.h).
struct RpmhCmd {
  uint32_t addr, data;
};

// `base` is the resource's RPMh address (cmd-db); each command's register is an offset from it. 0, -16 (no idle TCS), -22 (bad
// arguments) or -60 (not completed within 100 ms).
inline int rpmhSend(Rsc &rsc, const RscIo &io, const RpmhCmd *cmds, unsigned count, VrmResult &res);
inline int vrmSend(Rsc &rsc, const RscIo &io, uint32_t base, const VrmCmd *cmds, unsigned count, VrmResult &res)
{
  res = VrmResult();
  if (!io.rd || !io.wr || !io.sleepMs || !base || !cmds || !count || count > 3) return -22;
  RpmhCmd full[3];
  for (unsigned c = 0; c < count; ++c) full[c] = {base + cmds[c].reg, cmds[c].value};
  return rpmhSend(rsc, io, full, count, res);
}

// The transaction itself (BtRpmh.h's sequence, unchanged, over commands that each carry their address). Same answers as vrmSend.
inline int rpmhSend(Rsc &rsc, const RscIo &io, const RpmhCmd *cmds, unsigned count, VrmResult &res)
{
  res = VrmResult();
  if (!io.rd || !io.wr || !io.sleepMs || !cmds || !count || count > 3) return -22;
  for (unsigned c = 0; c < count; ++c)
    if (!cmds[c].addr) return -22;
  const RscLayout &l = rsc.layout;
  static const unsigned kOrder[3] = {2, 1, 0};
  for (unsigned k = 0; k < 3 && res.tcs < 0; ++k)
    if (!rsc.stuck[kOrder[k]] && io.rd(io.ctx, l.tcsStride * kOrder[k] + l.status)) res.tcs = int(kOrder[k]);
  if (res.tcs < 0) return -16;
  const uint32_t at = l.tcsStride * unsigned(res.tcs), bit = 1u << res.tcs, irqEnable = io.rd(io.ctx, 0), mask = (1u << count) - 1;
  if (io.rd(io.ctx, l.irqStatus) & bit) io.wr(io.ctx, l.irqClear, bit);
  for (unsigned c = 0; c < count; ++c) {
    const uint32_t cmd = at + l.cmdStride * c;
    io.wr(io.ctx, cmd + l.cmdMsgid, kMsgidWriteResp);
    io.wr(io.ctx, cmd + l.cmdAddr, cmds[c].addr);
    io.wr(io.ctx, cmd + l.cmdData, cmds[c].data);
  }
  io.wr(io.ctx, at + l.waitForCmpl, mask);
  io.wr(io.ctx, at + l.cmdEnable, mask);
  io.wr(io.ctx, 0, irqEnable | bit);
  const uint32_t control = io.rd(io.ctx, at + l.control);
  io.wr(io.ctx, at + l.control, control & ~kAmcTrigger);
  io.wr(io.ctx, at + l.control, control & ~(kAmcTrigger | kAmcEnable));
  io.wr(io.ctx, at + l.control, kAmcEnable);
  const uint32_t wakeSeen = io.wakeNow ? io.wakeNow(io.ctx) : 0;
  const bool armed = rsc.rscIrq && !rsc.guard.dead && (!io.arm || io.arm(io.ctx, bit));
  io.wr(io.ctx, at + l.control, kAmcEnable | kAmcTrigger);
  int woke = 0;
  for (;; ++res.waited) {
    uint32_t all = kCmdCompleted;
    for (unsigned c = 0; c < count; ++c) {
      res.status[c] = io.rd(io.ctx, at + l.cmdStride * c + l.cmdData + 4);
      all &= res.status[c];
    }
    res.irq = io.rd(io.ctx, l.irqStatus) & bit;
    res.done = pianoRpmhDone(rsc.irqOnly, res.irq, all, kCmdCompleted);
    if (res.done || res.waited >= kTcsPollMs) break;
    const bool live = io.wakeLive && io.wakeLive(io.ctx);
    uint32_t slice = 0;
    if (pianoRscWaitStep(armed && live, rsc.guard.dead, 10, kTcsPollMs - res.waited, &slice)) {
      if (io.wakeWait(io.ctx, wakeSeen, slice)) woke = 1;
      res.waited += slice - 1;   // the loop's ++res.waited makes the slice whole
    } else {
      io.sleepMs(io.ctx, 1);
    }
  }
  if (armed && io.disarm) io.disarm(io.ctx);
  if (res.done && armed && io.wakeLive && io.wakeLive(io.ctx)) {
    // A completion the wake delivered — or whose kick landed before the first wait could (the word moved since the
    // transaction began) — keeps the guard; one completed with no movement counts a miss — 3 in a row and the 1 ms
    // sleeps return for the boot (PianoRscIrq.h). The caller logs the guard's totals with its own RSC line.
    if (woke || (io.wakeNow && io.wakeNow(io.ctx) != wakeSeen)) pianoRscDelivered(&rsc.guard);
    else if (res.waited) pianoRscMissed(&rsc.guard, 3);
  }
  if (res.done) {
    io.wr(io.ctx, at + l.cmdEnable, 0);
    io.wr(io.ctx, l.irqClear, bit);
    io.wr(io.ctx, at + l.control, io.rd(io.ctx, at + l.control) & ~kAmcTrigger);
    io.wr(io.ctx, at + l.control, 0);
  } else {
    rsc.stuck[res.tcs] = true;
  }
  io.wr(io.ctx, 0, irqEnable);
  if (armed && io.finish) io.finish(io.ctx, res.done ? bit : 0);
  return res.done ? 0 : -60;
}

}  // namespace pianocamera
