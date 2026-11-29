// SPDX-License-Identifier: GPL-2.0-or-later
// M3: the verified mode transaction shared by the kernel slice and the timed host model.
#pragma once
#include "DpuNightShift.h"
#include "DpuModes.h"
#include "DpuPanel.h"
#include "DpuRefresh.h"

namespace pianodpu::modes {

using namespace slices;

template <class Io>
LinkLive readTiming(Io &io, const Link &link, unsigned l)
{
  const unsigned i = l + 1;
  return {
    link.hsyncCtl, link.period, io.rd(intfReg(i, kIntfVsyncWidth)),
    io.rd(intfReg(i, kIntfDispVStart)), io.rd(intfReg(i, kIntfDispVEnd)), io.rd(intfReg(i, kIntfDispHctl)),
    link.dsiTotal, io.rd(dsiReg(l, kDsiActiveH)), io.rd(dsiReg(l, kDsiActiveV)),
    liveProgFetch(link.config, io.rd(intfReg(i, kIntfProgFetch)))
  };
}

constexpr uint32_t shortWrite(uint8_t command, uint8_t value)
{
  return 0x00150000u | (uint32_t(value) << 8) | command;  // DCS short write with one parameter, virtual channel 0
}

template <class Io>
bool readCommandLink(Io &io, unsigned l, panel::LinkSaved &s)
{
  using namespace panel;
  s.ctrl = io.rd(dsiReg(l, kDsiCtrl));
  s.dma = io.rd(dsiReg(l, kDsiCmdDmaCtrl));
  s.dma1 = io.rd(dsiReg(l, kDsiDmaCtrl1));
  s.length = io.rd(dsiReg(l, kDsiDmaLength));
  s.intr = io.rd(dsiReg(l, kDsiIntrCtrl));
  s.trig = io.rd(dsiReg(l, kDsiTrigCtrl));
  s.ack = io.rd(dsiReg(l, kDsiAckErr));
  return (s.ctrl & (kCtrlEnable | kCtrlVideo)) == (kCtrlEnable | kCtrlVideo) &&
         (s.trig & kTrigDmaMask) == kTrigDmaSw && io.rd(dsiReg(l, kDsiTpgCtrl)) == 0 &&
         !(io.rd(dsiReg(l, kDsiStatus0)) & kStatusDmaBusy);
}

constexpr uint32_t lineNs(unsigned htotal) { return uint32_t(1000000000ull * htotal / kPixelClockHz); }


inline bool sameCommandConfig(const panel::LinkSaved &a, const panel::LinkSaved &b)
{
  return a.ctrl == b.ctrl && a.dma == b.dma && a.dma1 == b.dma1 && a.length == b.length && a.trig == b.trig &&
         (a.intr & panel::kIntEnables) == (b.intr & panel::kIntEnables);
}

struct Options {
  refresh::Db db = refresh::Db::sunuefi;
  bool boe = true;
  bool hwGatedAhb = false;
  bool panelUnavailable = false;
  bool allowUnqualified = false;  // host model exercise of all hardware timings
  unsigned fixedHz = kBootModeHz;
  bool runtime = false;           // verified 120 Hz boot profile, 60/120 only
  unsigned previousHz = 0;
  // The idle refresh's internal caller (DpuIdle.h, runtime only): any rate of the 120 Hz VFP family (vfpRate) as source and target,
  // the same verified transaction (no rate-group command: the family shares B2/B3).
  bool vfpFamily = false;
  bool initialCadence = false;  // 120 Hz handoff and its 60 Hz recovery transaction
};

enum class ColorReplay { verified, restored, unverified };
inline ColorReplay noColorReplay() { return ColorReplay::verified; }

template <class Io>
ColorReplay replayModePcc(Io &io, const LivePath &path, const pcc::PanelPcc &last, uint32_t timeoutUs)
{
  if (!path.ok || path.ctl < 0 || path.dspps != pcc::kPanelDspps || io.rd(ctlReg(unsigned(path.ctl), kCtlFlush)))
    return ColorReplay::unverified;
  if (pcc::applyPrograms(io, path, last.dspp, timeoutUs).ok) return ColorReplay::verified;
  if (io.rd(ctlReg(unsigned(path.ctl), kCtlFlush))) return ColorReplay::unverified;
  return pcc::applyPrograms(io, path, last.dspp, timeoutUs).ok ? ColorReplay::restored : ColorReplay::unverified;
}

struct Result {
  unsigned from = 0;
  const char *why = nullptr;
  const char *restoreWhy = nullptr;
  bool reverted = false;
  bool timingTouched = false;
  bool timingOnly = false;  // timing readback and bonded motion passed despite a cadence mismatch
  bool firmwareOnly = false;  // original register plan restored, cadence observation unavailable
  bool timedOut = false;
  bool windowMissed = false;
  int ctl = -1;
  uint32_t pendingFlush = 0;
  uint32_t underruns = 0, restoreTransitionUnderruns = 0;
  CounterInit counters;
  Rate rate;
  unsigned cadenceAttempts = 0;
  bool bondedMotion = false;
  Frames runtimeEdges[2];  // observed bonded frame counters in mach_absolute_time-derived microseconds
};

template <class Log>
void logFailure(const Result &r, unsigned hz, Log log)
{
  if (r.pendingFlush) {
    log("mode: %u -> %u Hz: %s (CTL%d, CTL_FLUSH 0x%08x); refused", r.from, hz, r.why, r.ctl, r.pendingFlush);
  } else if (r.counters.sampled && !r.counters.moving) {
    const auto &c = r.counters;
    log("mode: %u -> %u Hz: %s (count-en %x/%x, frame deltas %d/%d, lines %u/%u -> %u/%u, line moved %u/%u); refused",
        r.from, hz, r.why, c.countEn[0], c.countEn[1], c.frameDelta[0], c.frameDelta[1], c.firstLine[0], c.firstLine[1],
        c.lastLine[0], c.lastLine[1], unsigned(c.lineMoved[0]), unsigned(c.lineMoved[1]));
  } else {
    log("mode: %u -> %u Hz: %s; %s%s", r.from, hz, r.why,
        r.restoreWhy ? "scanout unverified: " : r.reverted ? "old mode restored; switching disabled" : "refused",
        r.restoreWhy ? r.restoreWhy : "");
  }
}

// Use one bonded FIFO transfer of four short packets. The final header owns the last-packet flag.
// Check both line counters again with local interrupts off, including when firmware has enabled the DMA block.
template <class Io>
const char *sendRateGroup(Io &io, const RateGroup &group, const LinkWords &timing, bool &transmitted, bool restoring = false)
{
  using namespace panel;
  constexpr unsigned lo = kVActiveEnd + 4, kLeadLines = 8, kTailLines = 24;
  transmitted = false;
  if (!group.count || group.count > sizeof group.w / sizeof group.w[0]) return "invalid DSI rate group";
  if (!timing.htotal || timing.htotal > UINT16_MAX || timing.vtotal < lo + kLeadLines + kTailLines)
    return "no common DSI front porch for the command";
  LinkSaved saved[2];
  const bool ready[] = {readCommandLink(io, 0, saved[0]), readCommandLink(io, 1, saved[1])};
  if ((!ready[0] || !ready[1]) && (!restoring || (!ready[0] && !ready[1])))
    return "DSI command path is not idle in software-triggered video mode";
  uint32_t packets[4];
  for (unsigned i = 0; i < group.count; ++i)
    packets[i] = shortWrite(group.w[i].command, group.w[i].param);
  packets[group.count - 1] |= 0x80000000u;
  const uint32_t bytes = group.count * sizeof(uint32_t);
  bool prepared = true;
  bool triggered[2] = {};
  bool done[2] = {};
  uint64_t blankStart = 0, blankUs = 0;
  for (unsigned l = 0; l < 2; ++l) {
    if (!ready[l]) continue;
    const auto &s = saved[l];
    const uint32_t dma = (s.dma & ~(kDmaBroadcast | kDmaMaster | kDmaLowPower)) | kDmaFromBuffer;
    prepared &= io.wr(dsiReg(l, kDsiIntrCtrl), (s.intr & kIntEnables) | kIntDmaDone);
    prepared &= io.wr(dsiReg(l, kDsiCtrl), s.ctrl | kCtrlCommand);
    prepared &= io.wr(dsiReg(l, kDsiTpgCtrl), kTpgFifo);
    prepared &= io.wr(dsiReg(l, kDsiCmdDmaCtrl), dma);
    prepared &= io.wr(dsiReg(l, kDsiDmaCtrl1), s.dma1 & ~kDmaCtrl1Bit);
    prepared &= io.wr(dsiReg(l, kDsiDmaLength), bytes);
    prepared &= io.rd(dsiReg(l, kDsiTpgCtrl)) == kTpgFifo &&
                io.rd(dsiReg(l, kDsiCmdDmaCtrl)) == dma &&
                io.rd(dsiReg(l, kDsiDmaCtrl1)) == (s.dma1 & ~kDmaCtrl1Bit) &&
                io.rd(dsiReg(l, kDsiDmaLength)) == bytes &&
                io.rd(dsiReg(l, kDsiCtrl)) == (s.ctrl | kCtrlCommand) &&
                !(io.rd(dsiReg(l, kDsiIntrCtrl)) & kIntDmaDone);
    if (prepared)
      for (unsigned i = 0; i < group.count; ++i) prepared &= io.wr(dsiReg(l, kDsiTpgFifo), packets[i]);
  }
  const char *why = prepared ? "no common DSI front porch for the command" : "DSI command setup failed read-back";
  if (prepared) {
    const unsigned vtotal = timing.vtotal, hi = vtotal - kTailLines;
    for (unsigned attempt = 0; attempt < 3; ++attempt) {
      if (!waitLines(io, lo + kLeadLines, hi, vtotal, 55000, lineNs(timing.htotal))) break;
      const uintptr_t irq = io.irqOff();
      const unsigned a = io.rd(intfReg(1, kIntfLineCount)), b = io.rd(intfReg(2, kIntfLineCount));
      const bool blank = a >= lo && a <= hi && b >= lo && b <= hi;
      if (blank) {
        blankUs = uint64_t(vtotal - (a > b ? a : b) - 1) * lineNs(timing.htotal) / 1000;
        blankStart = io.nowUs();
        for (unsigned l = 0; l < 2; ++l)
          if (ready[l]) triggered[l] = io.wr(dsiReg(l, kDsiTrigDma), 1);
      }
      io.irqRestore(irq);
      if (blank) {
        transmitted = triggered[0] || triggered[1];
        why = triggered[0] && triggered[1] ? nullptr : "a DSI DMA trigger was refused";
        if (!ready[0] || !ready[1]) why = "panel restore incomplete: a DSI command engine stayed busy";
        break;
      }
      io.delayUs(25);
    }
  }
  const uint64_t start = io.nowUs();
  do {
    for (unsigned l = 0; l < 2; ++l)
      done[l] = !triggered[l] ||
                ((io.rd(dsiReg(l, kDsiIntrCtrl)) & kIntDmaDone) && !(io.rd(dsiReg(l, kDsiStatus0)) & kStatusDmaBusy));
    const uint64_t now = io.nowUs();
    if (done[0] && done[1]) {
      if (!why && now - blankStart >= blankUs) why = "DSI DMA completion was not observed inside the common front porch";
      break;
    }
    if (now - blankStart < blankUs && now - start < 250) io.delayUs(2);
    else io.sleepMs(1);
  } while (io.nowUs() - start < kDmaDoneTimeoutUs);
  for (unsigned l = 0; l < 2; ++l) {
    if (!ready[l]) continue;
    if (!done[l]) {
      why = "DSI rate-group DMA timed out";
      continue;  // the controller still owns the FIFO
    }
    const auto &s = saved[l];
    constexpr uint32_t kDsiErrorStatus = 1u << 24;
    if (triggered[l] && ((io.rd(dsiReg(l, kDsiAckErr)) & ~s.ack) ||
                         (io.rd(dsiReg(l, kDsiIntrCtrl)) & kDsiErrorStatus & ~s.intr)))
      why = "DSI rate-group command reported an error";
    bool restored = io.wr(dsiReg(l, kDsiIntrCtrl), (s.intr & kIntEnables) | kIntDmaDone);
    restored &= io.wr(dsiReg(l, kDsiTpgCtrl), 0);
    // Same FIFO cleanup as the SM8750 command path. The timing transaction has already released DB mode.
    restored &= io.wr(dsiReg(l, kDsiShadow[2]), 1);
    io.delayUs(1);
    restored &= io.wr(dsiReg(l, kDsiShadow[2]), 0);
    restored &= io.wr(dsiReg(l, kDsiCmdDmaCtrl), s.dma);
    restored &= io.wr(dsiReg(l, kDsiDmaCtrl1), s.dma1);
    restored &= io.wr(dsiReg(l, kDsiDmaLength), s.length);
    restored &= io.wr(dsiReg(l, kDsiCtrl), s.ctrl);
    LinkSaved after;
    if (!restored || io.rd(dsiReg(l, kDsiShadow[2])) != 0 ||
        !readCommandLink(io, l, after) || !sameCommandConfig(s, after))
      why = "DSI command restore failed read-back";
  }
  return why;
}

template <class Io>
const char *stageTiming(Io &io, const LivePath &p, const LinkWords from[2], const LinkWords to[2],
                        const refresh::DbWords &db, const LinkWords &window, bool &touched,
                        bool runtime, bool &timedOut, bool clearUnderruns = false, bool *windowMissed = nullptr)
{
  const unsigned ctl = unsigned(p.ctl);
  const uint32_t windowBudget = runtime ? frameBudgetUs(window.hz) : 55000;
  const uint64_t windowStart = runtime ? io.nowUs() : 0;
  if (!waitLines(io, 200, 1000, window.vtotal, windowBudget, lineNs(window.htotal)) ||
      (runtime && io.nowUs() - windowStart > windowBudget)) {
    timedOut = true;
    if (windowMissed) *windowMissed = true;
    return "INTF line counter did not reach the timing window";
  }
  const uintptr_t irq = io.irqOff();
  const unsigned a = io.rd(intfReg(1, kIntfLineCount)), b = io.rd(intfReg(2, kIntfLineCount));
  if (a < 190 || a > 1010 || b < 190 || b > 1010) {
    io.irqRestore(irq);
    if (windowMissed) *windowMissed = true;
    return "both INTFs did not stay inside the timing window";
  }
  if (clearUnderruns && !io.clearModeUnderruns()) {
    io.irqRestore(irq);
    return "could not clear stale INTF underrun status";
  }

  touched = true;
  bool ok = true;
  for (unsigned l = 0; l < 2; ++l) {
    ok &= io.wr(dsiReg(l, db.mode), 1);
    ok &= io.rd(dsiReg(l, db.mode)) == 1;
    if (!ok) break;    // keep TOTAL out of the active bank if DB enable failed
    ok &= io.wr(dsiReg(l, kDsiTotal), to[l].dsiTotal);
    if (!ok) break;
    ok &= io.wr(dsiReg(l, db.flush), 1);
  }
  for (unsigned l = 0; l < 2 && ok; ++l) {
    const unsigned i = l + 1;
    const auto &old = from[l], &w = to[l];
    if (old.hsyncCtl != w.hsyncCtl) ok &= io.wr(intfReg(i, kIntfHsyncCtl), w.hsyncCtl);
    if (old.vsyncWidth != w.vsyncWidth) ok &= io.wr(intfReg(i, kIntfVsyncWidth), w.vsyncWidth);
    if (old.dispVStart != w.dispVStart) ok &= io.wr(intfReg(i, kIntfDispVStart), w.dispVStart);
    if (old.dispVEnd != w.dispVEnd) ok &= io.wr(intfReg(i, kIntfDispVEnd), w.dispVEnd);
    if (old.progFetch != w.progFetch) ok &= io.wr(intfReg(i, kIntfProgFetch), w.progFetch);
    if (old.period != w.period) ok &= io.wr(intfReg(i, kIntfVsyncPeriod), w.period);
  }
  if (ok) ok = io.wr(ctlReg(ctl, kCtlIntfFlush), kIntfFlushDsi) && io.wr(ctlReg(ctl, kCtlFlush), kFlushIntf);
  const uint32_t storedFrame = io.rd(intfReg(1, kIntfFrameCount));   // inside the window: the latch belongs to the next edge
  io.irqRestore(irq);
  if (!ok) return "a timing store or the DSI DB mode read-back failed";
  // Runtime: the latch must be the first frame edge after the stores. Judged by INTF1's frame counter, not by when the poll saw the
  // flush clear: a poll that wakes late (timer coalescing, deep CPU idle) is no anomaly as long as it looks before the second edge.
  // (2026-11-29 pw10-1723: the elapsed-time rule left the down-switch 2.7..5.6 ms of wake-up slack.)
  const uint32_t latchBudget = runtime ? 2 * frameBudgetUs(window.hz) : refresh::kLatchTimeoutUs;
  const int32_t latch = waitFlush(io, ctl, kFlushIntf, latchBudget);
  const uint32_t latchedFrame = io.rd(intfReg(1, kIntfFrameCount));
  if (latch < 0 || (runtime && latchedFrame - storedFrame > 1)) {
    timedOut = true;
    return latch < 0 ? "CTL did not latch the new timing" : "CTL latched the new timing late (not at the first frame edge)";
  }
  for (unsigned l = 0; l < 2; ++l) {
    ok &= io.wr(dsiReg(l, db.mode), 0);
    ok &= io.rd(dsiReg(l, db.mode)) == 0;
  }
  return ok ? nullptr : "DSI timing DB mode did not clear";
}

template <class Io>
const char *verifyTiming(Io &io, const LivePath &before, const LinkWords words[2], bool hwGatedAhb)
{
  const LivePath p = readPath(io, hwGatedAhb);
  if (!p.ok) return p.why;
  if (p.ctl != before.ctl || p.intfActive != before.intfActive || p.intfMaster != before.intfMaster)
    return "the bonded CTL path changed";
  for (unsigned l = 0; l < 2; ++l) {
    if (p.link[l].config != before.link[l].config || p.link[l].dsiCtrl != before.link[l].dsiCtrl ||
        p.link[l].dsiTrig != before.link[l].dsiTrig || io.rd(intfReg(l + 1, kIntfHsyncSkew)) != 0)
      return "an INTF or DSI control word changed";
    if (const char *diff = firstDifference(words[l], readTiming(io, p.link[l], l))) return diff;
  }
  return nullptr;
}

template <class Io>
bool waitBondedEdge(Io &io, const LinkWords &mode, const Frames &first, Frames &edge)
{
  const uint32_t budget = frameBudgetUs(mode.hz);
  for (;;) {
    // Read the line first. A wrap between line and frame reads then looks
    // like an edge or a short wait, never a full-frame sleep past the edge.
    const uint32_t line = io.rd(intfReg(1, kIntfLineCount));
    edge = readFrames(io);
    const uint64_t elapsed = edge.us - first.us;
    if (elapsed >= budget) return false;
    const uint32_t a = edge.f[0] - first.f[0], b = edge.f[1] - first.f[1];
    if (a > 1 || b > 1) return false;
    if (a && b) return true;
    const uint64_t left = line < mode.vtotal ? (mode.vtotal - line) * uint64_t(lineNs(mode.htotal)) / 1000 : 0;
    if (!a && !b && left > 2000 && budget - elapsed > 1000) io.sleepMs(1);
    else io.delayUs(40);
  }
}

// The runtime cadence check, independent of when the polling thread wakes (2026-11-29, pw10-1723: the edge-to-edge measure failed a
// 120 -> 30 Hz down-switch as "frame counters disagree" on a live, deeply idle tablet: a 2 % tolerance is 0.67 ms at 30 Hz, and an
// IOSleep(1) waking late puts the observed edge that much after the real one). Two positions of both links, each read with interrupts
// off inside the active lines (frame counter, line counter, frame counter again: no edge in between, far from the frame start and the
// front porch, so a counter that steps at another line than 0 changes nothing), one or more frames apart. Each position gives its
// frame start: the read time minus line x line time (the line time is the family's fixed one). The period is the distance between
// the two frame starts over the frames counted between them, on each link; the links must count the same frames.
constexpr unsigned kPositionLo = kVsync + kVbp + 300, kPositionHi = kVActiveEnd - 300;   // lines 406..1942
struct Position {
  bool ok = false;
  uint32_t frame[2] = {0, 0}, line[2] = {0, 0};
  uint64_t startNs[2] = {0, 0};   // the frame start each link's reading implies
};
template <class Io>
Position readPosition(Io &io, uint64_t linePs)
{
  Position p;
  for (unsigned attempt = 0; attempt < 3 && !p.ok; ++attempt) {
    const uintptr_t irq = io.irqOff();
    const uint64_t t0 = io.nowUs();
    uint32_t f0[2], f1[2];
    for (unsigned l = 0; l < 2; ++l) {
      f0[l] = io.rd(intfReg(l + 1, kIntfFrameCount));
      p.line[l] = io.rd(intfReg(l + 1, kIntfLineCount));
      f1[l] = io.rd(intfReg(l + 1, kIntfFrameCount));
    }
    const uint64_t t1 = io.nowUs();
    io.irqRestore(irq);
    p.ok = true;
    for (unsigned l = 0; l < 2; ++l) {
      p.ok &= f0[l] == f1[l] && p.line[l] >= kPositionLo && p.line[l] <= kPositionHi;
      p.frame[l] = f1[l];
      p.startNs[l] = (t0 + t1) * 500 - p.line[l] * linePs / 1000;
    }
  }
  return p;
}
template <class Io>
bool waitPosition(Io &io, const LinkWords &mode, uint64_t linePs, uint32_t timeoutUs, Position &p)
{
  const uint64_t start = io.nowUs();
  for (;;) {
    const uint64_t elapsed = io.nowUs() - start;
    if (elapsed >= timeoutUs) return false;
    const uint32_t left = timeoutUs - uint32_t(elapsed);
    if (!waitLines(io, kPositionLo + 10, kPositionHi - 10, mode.vtotal, left, uint32_t(linePs / 1000))) return false;
    p = readPosition(io, linePs);
    if (p.ok) return true;
    // K11 #6: a position read that failed (an edge between its reads) retries after the vsync wake where the line is
    // live (the counters have settled again by then); the 100 us spin stays without it.
    const uint64_t used = io.nowUs() - start;
    if (used >= timeoutUs) return false;
    const uint32_t after = timeoutUs - uint32_t(used);
    if (!io.waitEdge(after < 1500 ? (after ? after : 1) : 1500)) io.delayUs(100);
  }
}
template <class Io>
Rate measureRuntimePeriod(Io &io, const LinkWords &mode, Frames (&edges)[2])
{
  if (!mode.vtotal || !mode.htotal || !mode.hz) return {};
  const uint64_t linePs = 1000000000000ull * mode.htotal / kPixelClockHz;
  const uint32_t budget = 3 * frameBudgetUs(mode.hz);   // per position: a late wake costs at most another frame
  Position a, b;
  if (!waitPosition(io, mode, linePs, budget, a)) return {};
  // Sleep to just before the next frame's position window, then take the second position there (or in a later frame).
  const uint64_t toNextUs = (uint64_t(mode.vtotal - a.line[0]) + kPositionLo) * linePs / 1000000;
  if (toNextUs > 2500) io.sleepMs(uint32_t((toNextUs - 1500) / 1000));
  for (unsigned k = 0; k < 4; ++k) {
    if (!waitPosition(io, mode, linePs, budget, b)) return {};
    if (b.frame[0] != a.frame[0] || b.frame[1] != a.frame[1]) break;
    io.delayUs(uint32_t((kPositionHi - b.line[0] + 20) * linePs / 1000000));   // still a's frame: past its window
  }
  Rate r;
  r.frames[0] = b.frame[0] - a.frame[0];
  r.frames[1] = b.frame[1] - a.frame[1];
  if (!r.frames[0] || r.frames[0] > 64 || b.startNs[0] <= a.startNs[0]) return {};
  const uint64_t ns = b.startNs[0] - a.startNs[0];
  r.us = (ns + 500) / 1000;
  r.milliHz = (uint64_t(r.frames[0]) * 1000000000000ull + ns / 2) / ns;
  // The halves in lockstep: the same frames counted, and each half's period the same to within a line.
  const uint64_t other = b.startNs[1] > a.startNs[1] ? b.startNs[1] - a.startNs[1] : 0;
  const uint64_t skew = other > ns ? other - ns : ns - other;
  r.lockstep = r.frames[0] == r.frames[1] && other && skew <= linePs / 1000 * r.frames[0] + 2000;
  edges[0] = {{a.frame[0], a.frame[1]}, a.startNs[0] / 1000};
  edges[1] = {{b.frame[0], b.frame[1]}, b.startNs[0] / 1000};
  return r;
}

// Timed active-line positions separate the observation time from the hardware frame start.
// Five intervals must independently agree with the target on both links. Permit one missing
// count per link over the entire window, and retain the raw counts for the console.
constexpr unsigned kInitialIntervals = 5, kInitialAttempts = 3;
inline bool cadenceFits(uint32_t frames, uint64_t ns, unsigned hz)
{
  if (!frames || !ns || ns > 2000000000ull) return false;
  const uint64_t observed = uint64_t(frames) * 1000000000ull, expected = ns * hz;
  return observed >= expected - expected / 50 && observed <= expected + expected / 50;
}

struct InitialWindow {
  Position first, previous;
  unsigned intervals = 0;
  bool missed[2] = {}, valid = true, bonded = true;
  Rate rate;

  void add(const Position &next, unsigned hz)
  {
    if (!previous.ok) {
      first = previous = next;
      return;
    }
    ++intervals;
    for (unsigned l = 0; l < 2; ++l) {
      const uint32_t frames = next.frame[l] - previous.frame[l];
      const uint64_t ns = next.startNs[l] - previous.startNs[l];
      const int64_t skew = int64_t(frames) - uint32_t(next.frame[1-l] - previous.frame[1-l]);
      bonded &= frames && frames <= 256 && ns && ns <= 2000000000ull && skew >= -1 && skew <= 1;
      if (!cadenceFits(frames, ns, hz)) {
        if (!missed[l] && frames && cadenceFits(frames + 1, ns, hz)) missed[l] = true;
        else valid = false;
      }
      rate.frames[l] = next.frame[l] - first.frame[l];
    }
    const uint64_t ns = next.startNs[0] - first.startNs[0];
    rate.us = ns / 1000;
    rate.milliHz = rate.us ? uint64_t(rate.frames[0]) * 1000000000ull / rate.us : 0;
    const uint32_t a = rate.frames[0] + missed[0], b = rate.frames[1] + missed[1];
    rate.lockstep = valid && intervals == kInitialIntervals && a == b &&
                    cadenceFits(a, ns, hz) && cadenceFits(b, next.startNs[1] - first.startNs[1], hz);
    previous = next;
  }
};

template <class Io>
Rate measureInitialCadence(Io &io, const LinkWords &mode, unsigned &attempts, bool *bondedMotion)
{
  const uint64_t linePs = 1000000000000ull * mode.htotal / kPixelClockHz;
  const uint32_t budget = 3 * frameBudgetUs(mode.hz);
  Rate last;
  for (unsigned i = 0; i < kInitialAttempts; ++i) {
    ++attempts;
    InitialWindow window{};
    const uint64_t start = io.nowUs();
    for (unsigned sample = 0; sample <= kInitialIntervals; ++sample) {
      if (sample) io.sleepMs((4000 + mode.hz - 1) / mode.hz);
      Position p;
      if (!waitPosition(io, mode, linePs, budget, p)) break;
      window.add(p, mode.hz);
    }
    last = window.rate;
    if (bondedMotion) {
      const int64_t skew = int64_t(last.frames[0]) - last.frames[1];
      *bondedMotion = window.intervals == kInitialIntervals && window.bonded && skew >= -1 && skew <= 1;
    }
    if (last.lockstep) break;
    if (!window.intervals) last.us = io.nowUs() - start;
  }
  return last;
}

inline constexpr char kCadenceRefused[] = "frame counters disagree with the target cadence";

template <class Io>
const char *verifyScanHealth(Io &io, const LinkWords &mode, uint32_t *underruns)
{
  const uintptr_t irq = io.irqOff();
  const unsigned a = io.rd(intfReg(1, kIntfLineCount)), b = io.rd(intfReg(2, kIntfLineCount));
  io.irqRestore(irq);
  const unsigned phase = a >= b ? a - b : b - a;
  if (a >= mode.vtotal || b >= mode.vtotal || (phase > 12 && phase < mode.vtotal - 12))
    return "INTF line counters are out of phase";
  const uint32_t pending = io.modeUnderruns();
  if (underruns) *underruns = pending;
  if (pending) return "an INTF underran";
  return nullptr;
}

template <class Io>
const char *verifyRate(Io &io, const LinkWords &mode, Rate &rate, Frames (*runtimeEdges)[2], uint32_t *underruns = nullptr,
                       unsigned *initialAttempts = nullptr, bool *bondedMotion = nullptr)
{
  rate = initialAttempts ? measureInitialCadence(io, mode, *initialAttempts, bondedMotion) :
         runtimeEdges ? measureRuntimePeriod(io, mode, *runtimeEdges) : measureRate(io, 38);
  const uint64_t expected = mode.hz * 1000ull, tolerance = expected / 50;
  if (!rate.lockstep || (!initialAttempts && (rate.milliHz + tolerance < expected || rate.milliHz > expected + tolerance)))
    return kCadenceRefused;
  return verifyScanHealth(io, mode, underruns);
}

template <class Io, class Replay = decltype(&noColorReplay)>
Result switchTiming(Io &io, unsigned hz, const Options &o, Replay replay = noColorReplay)
{
  Result r;
  if (o.vfpFamily ? !(o.runtime && o.fixedHz == kInheritedModeHz && vfpRate(hz))
                  : (o.runtime || !o.allowUnqualified) && !admitsRate(hz, o.fixedHz, o.runtime)) {
    r.why = "the requested mode is not qualified";
    return r;
  }
  if (o.panelUnavailable) {
    r.why = "the panel is off or its scanout is unavailable";
    return r;
  }
  const Mode *listed = modeByHz(hz);
  const Mode targetMode = o.vfpFamily ? familyMode(hz) : listed ? *listed : Mode{0, 0, 0, 0, 0};
  const Mode *target = targetMode.hz ? &targetMode : nullptr;
  const auto db = refresh::dbWords(o.db);
  if (!target || !db.mode) {
    r.why = "unsupported mode or DSI shadow layout";
    return r;
  }
  LivePath p = readPath(io, o.hwGatedAhb);
  if (!p.ok || p.intfActive != kIntfFlushDsi || p.intfMaster != 2) {
    r.why = p.ok ? "unexpected bonded CTL interface routing" : p.why;
    return r;
  }
  LinkWords before[2], after[2];
  for (unsigned l = 0; l < 2; ++l) {
    const LinkLive live = readTiming(io, p.link[l], l);
    const Geometry g = geometry(live, io.rd(intfReg(l + 1, kIntfHsyncSkew)));
    if (!g.ok || g.skew) {
      r.why = !g.ok ? g.why : "unexpected INTF timing skew";
      return r;
    }
    for (const Mode &m : kModes) {
      const auto w = plan(g, m);
      if (w.pixelClockHz == kPixelClockHz && !firstDifference(w, live)) before[l] = w;
    }
    const unsigned liveHtotal = live.hsyncCtl >> 16, liveVtotal = liveHtotal ? live.period / liveHtotal : 0;
    if (o.vfpFamily && !before[l].hz && liveVtotal && kFamilyLinesPerSecond % liveVtotal == 0) {
      const Mode m = familyMode(kFamilyLinesPerSecond / liveVtotal);   // a family rate an earlier idle switch left
      const auto w = m.hz ? plan(g, m) : LinkWords{};
      if (w.hz && w.pixelClockHz == kPixelClockHz && !firstDifference(w, live)) before[l] = w;
    }
    after[l] = plan(g, *target);
    if (!before[l].hz || (l && before[l].hz != before[0].hz) || after[l].pixelClockHz != kPixelClockHz ||
        ((p.link[l].config & kIntfConfigProgFetchEn) && !g.fetchLines)) {
      r.why = "live timing or programmable fetch is outside the panel's mode family";
      return r;
    }
    if (io.rd(dsiReg(l, db.mode)) != 0) {
      r.why = "DSI timing DB mode is already in use";
      return r;
    }
  }
  r.from = before[0].hz;
  if (o.previousHz && r.from != o.previousHz) {
    r.why = "live rate differs from the published mode";
    return r;
  }
  if (o.vfpFamily ? !vfpRate(r.from) : (o.runtime || !o.allowUnqualified) && !dynamicRate(r.from)) {
    r.why = "the inherited mode is not qualified for the boot switch";
    return r;
  }
  const Mode *previousListed = modeByHz(r.from);
  const Mode previousMode = o.vfpFamily ? familyMode(r.from) : *previousListed;
  const Mode &previous = previousMode;
  const bool groupChanges = !sameGroup(previous, *target);
  panel::LinkSaved saved[2];
  if (groupChanges && (!readCommandLink(io, 0, saved[0]) || !readCommandLink(io, 1, saved[1]))) {
    r.why = "DSI command path is not idle in software-triggered video mode";
    return r;
  }
  r.ctl = p.ctl;
  r.pendingFlush = io.rd(ctlReg(unsigned(p.ctl), kCtlFlush));
  if (r.pendingFlush) {
    r.why = "CTL flush is pending";
    return r;
  }
  if (o.runtime) {
    // The boot handshake already enabled and verified these counters. Check
    // current scan progress on both links before attempting a timing store.
    const unsigned a = io.rd(intfReg(1, kIntfLineCount)), b = io.rd(intfReg(2, kIntfLineCount));
    io.delayUs(100);
    const unsigned c = io.rd(intfReg(1, kIntfLineCount)), d = io.rd(intfReg(2, kIntfLineCount));
    if (a >= before[0].vtotal || b >= before[1].vtotal || c >= before[0].vtotal || d >= before[1].vtotal || a == c || b == d) {
      r.why = "INTF line counters are not advancing";
      return r;
    }
    if (r.from == hz) return r;
  } else {
    uint64_t began = o.initialCadence ? io.nowUs() : 0;
    r.counters = initCounters(io, p);
    if (!r.counters.moving && o.initialCadence) {
      // COUNT_EN can precede the first live vblank on the inherited engine.
      began = io.nowUs();
      r.counters = initCounters(io, p);
    }
    if (!r.counters.moving) {
      if (o.initialCadence) {
        r.rate.frames[0] = uint32_t(r.counters.frameDelta[0]);
        r.rate.frames[1] = uint32_t(r.counters.frameDelta[1]);
        r.rate.us = io.nowUs() - began;
      }
      r.why = "INTF counters not advancing in lockstep";
      return r;
    }
  }
  if (hz == kHighModeHz && !o.allowUnqualified && !io.voteModeBandwidth(*target)) {
    r.why = "the 144 Hz MM0 bandwidth vote did not complete";
    return r;
  }
  if (r.from == hz) {
    r.why = verifyRate(io, before[0], r.rate, nullptr, &r.underruns, o.initialCadence ? &r.cadenceAttempts : nullptr, &r.bondedMotion);
    return r;
  }
  if (!o.runtime && !io.clearModeUnderruns()) {
    r.why = "could not clear stale INTF underrun status";
    return r;
  }
  bool commandTriggered = false;
  r.why = stageTiming(io, p, before, after, db, before[0], r.timingTouched, o.runtime, r.timedOut, o.runtime, &r.windowMissed);
  if (!r.why) r.why = verifyTiming(io, p, after, o.hwGatedAhb);
  if (!r.why && groupChanges)
    r.why = sendRateGroup(io, rateGroup(*target, o.boe), after[0], commandTriggered);
  if (!r.why) r.why = verifyRate(io, after[0], r.rate, o.runtime ? &r.runtimeEdges : nullptr, &r.underruns,
                               o.initialCadence ? &r.cadenceAttempts : nullptr, &r.bondedMotion);
  // A rate estimate alone must not undo a latched fallback and then quarantine the
  // firmware surface on the same estimate during rollback. Require both counters moving,
  // correct bonded phase, no underrun and the independent timing readback below.
  if (o.initialCadence && hz == kBootModeHz && r.why == kCadenceRefused &&
      r.bondedMotion && !verifyScanHealth(io, after[0], &r.underruns)) {
    r.timingOnly = true;
    r.why = nullptr;
  }
  if (!r.why) r.why = verifyTiming(io, p, after, o.hwGatedAhb);
  const auto verifyCombined = [&](const LinkWords words[2]) -> const char * {
    if (io.rd(ctlReg(unsigned(p.ctl), kCtlFlush))) return "combined CTL flush did not clear";
    if (io.modeUnderruns()) return "underrun during PCC replay";
    return verifyTiming(io, p, words, o.hwGatedAhb);
  };
  if (!r.why && o.runtime) {
    const ColorReplay color = replay();
    const bool pending = io.rd(ctlReg(unsigned(p.ctl), kCtlFlush));
    if (color == ColorReplay::unverified || pending) {
      r.why = "target timing and PCC could not be verified together";
      r.restoreWhy = pending ? "combined CTL flush did not clear" : "PCC replay and restore failed";
      return r;
    }
    r.why = verifyCombined(after);
    if (!r.why && color == ColorReplay::restored) r.why = "PCC replay failed; previous PCC verified";
  }
  if (!r.why || !r.timingTouched) return r;

  r.timingOnly = false;
  r.reverted = true;
  const auto recovery = readPath(io, o.hwGatedAhb);
  const auto &clocks = recovery.clocks;
  if (!clocks.readable || !branchOn(clocks.byte[0]) || !branchOn(clocks.byte[1]) ||
      !branchOn(clocks.pclk[0]) || !branchOn(clocks.pclk[1])) {
    r.restoreWhy = "the display clock gate closed during the switch";
    return r;
  }
  if (recovery.ctl != p.ctl || recovery.intfActive != p.intfActive || recovery.intfMaster != p.intfMaster ||
      !recovery.link[0].engine() || !recovery.link[1].engine()) {
    r.restoreWhy = "the bonded CTL path changed during the switch";
    return r;
  }
  const auto &window = recovery.link[0].period == before[0].period ? before[0] : after[0];
  bool restoreTimedOut = false;
  r.restoreWhy = stageTiming(io, p, after, before, db, window, r.timingTouched, o.runtime, restoreTimedOut);
  // If the command was triggered, a partial transfer may have changed either panel half.
  // Restore the panel group after the old timing has latched, even when some read-back words are still wrong.
  if (!r.restoreWhy && commandTriggered) {
    bool restoredCommand = false;
    r.restoreWhy = sendRateGroup(io, rateGroup(previous, o.boe), before[0], restoredCommand, true);
  }
  if (!r.restoreWhy) r.restoreWhy = verifyTiming(io, p, before, o.hwGatedAhb);
  if (!r.restoreWhy && groupChanges) {
    for (unsigned l = 0; l < 2; ++l) {
      panel::LinkSaved restored;
      if (!readCommandLink(io, l, restored) || !sameCommandConfig(saved[l], restored))
        r.restoreWhy = "DSI command path was not restored";
    }
  }
  if (r.restoreWhy) return r;

  // The failed mode may still underrun up to the old timing latch and panel command.
  // Start the recovery observation only after old timing and command state read back.
  r.restoreTransitionUnderruns = io.modeUnderruns();
  if (!io.clearModeUnderruns()) {
    r.restoreWhy = "could not clear INTF underrun status on the restored timing";
    return r;
  }
  Rate restoredRate;
  Frames restoredEdges[2];
  unsigned restoreAttempts = 0;
  bool restoredMotion = false;
  r.restoreWhy = verifyRate(io, before[0], restoredRate, o.runtime ? &restoredEdges : nullptr, nullptr,
                            o.initialCadence ? &restoreAttempts : nullptr, &restoredMotion);
  if (o.initialCadence && r.restoreWhy == kCadenceRefused) {
    r.restoreWhy = verifyScanHealth(io, before[0], nullptr);
    r.timingOnly = !r.restoreWhy && restoredMotion;
    r.firmwareOnly = !r.restoreWhy && !restoredMotion;
  }
  if (!r.restoreWhy) r.restoreWhy = verifyTiming(io, p, before, o.hwGatedAhb);
  if (!r.restoreWhy && o.runtime) {
    if (replay() == ColorReplay::unverified)
      r.restoreWhy = "PCC could not be verified after timing rollback";
    else
      r.restoreWhy = verifyCombined(before);
  }
  return r;
}

enum class ModeOutcome { committed, rolledBack, unverified };

constexpr ModeOutcome outcome(const Result &r)
{
  if (!r.why) return ModeOutcome::committed;
  return r.reverted && !r.restoreWhy ? ModeOutcome::rolledBack : ModeOutcome::unverified;
}

// Exclude other CTL users for all attempts. Only pre-store contention can
// retry. Once timing was touched, its verification/rollback decides the call.
template <class Io, class Invalidate, class Replay>
Result switchRuntime(Io &io, unsigned hz, const Options &o, Invalidate invalidate, Replay replay)
{
  for (unsigned attempt = 0;; ++attempt) {
    const Result r = switchTiming(io, hz, o, replay);
    if (r.timingTouched) invalidate();
    if (r.timingTouched || attempt == 2 || (!r.pendingFlush && !r.windowMissed)) return r;
    if (r.pendingFlush) {
      const uint32_t budget = frameBudgetUs(r.from);
      const int32_t elapsed = waitFlush(io, unsigned(r.ctl), UINT32_MAX, budget);
      if (elapsed < 0 || uint32_t(elapsed) > budget) return r;
    }
  }
}

// Fixed startup's legacy replay. Runtime uses switchRuntime so PCC proof is
// part of the transaction result.
template <class Io, class Invalidate, class Replay>
Result switchTo(Io &io, unsigned hz, const Options &o, Invalidate invalidate, Replay replay)
{
  const Result r = switchTiming(io, hz, o);
  if (r.timingTouched) {
    invalidate();
    if (!r.restoreWhy) replay();
  }
  return r;
}

// Both calls run under the same CTL transaction lock. A second transaction is safe only
// when the first left the inherited timing untouched. All ordinary runtime admission stays fixed.
template <class Io, class Invalidate, class Replay, class Observe>
Result switchInitial(Io &io, unsigned &hz, Options options, Invalidate invalidate, Replay replay, Observe observe)
{
  options.initialCadence = hz == kInheritedModeHz;
  Result r = switchTo(io, hz, options, invalidate, replay);
  if (!options.initialCadence) return r;
  const bool fallback = r.why && !options.panelUnavailable && r.from == hz && !r.timingTouched;
  observe(hz, r, fallback ? "try-60" : r.why ? "refused" : "verified");
  if (fallback) {
    hz = options.fixedHz = kBootModeHz;
    r = switchTo(io, hz, options, invalidate, replay);
    const char *decision = r.timingOnly ? "fallback-60-timing" : "fallback-60";
    if (r.why) {
      decision = r.reverted && !r.firmwareOnly ? (r.timingOnly ? "restored-timing" : "restored") : "firmware";
      if (r.restoreWhy) decision = "fault";
    }
    observe(hz, r, decision);
  }
  return r;
}

}  // namespace pianodpu::modes
