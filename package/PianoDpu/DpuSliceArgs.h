// SPDX-License-Identifier: GPL-2.0-or-later
// Boot options for the writing slices. The caller supplies the boot-argument readers.
#pragma once
#include "../include/PianoDriverDefaults.h"
#include <string.h>
#include "DpuIdle.h"
#include "DpuModes.h"
#include "DpuRefresh.h"
#include "PianoDpuFlipClient.h"

namespace pianodpu::slices {

constexpr unsigned kRefreshOff = 0, kRefreshAuto = 1, kRefreshPlan = 2;

struct SliceArgs {
  unsigned level = 0;
  unsigned refresh = kRefreshOff, refreshDb = 1, refreshTest = 0;
  unsigned modeHz = 0;
  bool dynamicRefresh = false;
  bool presentationRefresh = false;
  bool directScanout = false;
  refresh::PolicyConfig policy;
  unsigned pcc = 0, pccEncode = 1, pccNegative = 0;
  bool nightShift = false;
  bool pccTest = false;
  int32_t pccTestMilli[3] = {1000, 1000, 1000};
  unsigned panel = 0, panelEngines = 1, panelHs = 0, panelTest = 0;
  bool panelTrace = false, panelVideoOnly = true;
  unsigned panelMode = 1;   // piano-dpu-panel-mode: machdep.piano_dpu_panel's boot value (DpuSlices.cpp)
  unsigned ahbVote = 0;   // piano-dpu-ahb-vote: 1 = the gate's Linux rule for GCC's display AHB (DpuAhbVote.h)
  idle::Settings idle;    // piano-dpu-idle-refresh and its parameters (DpuIdle.h); the sysctls change them live

  // A hardware pair owns the scanout rate. A presentation pair keeps the
  // 120 Hz lit scanout and can still use the display-off downshift.
  const char *idleRefusal() const
  {
    if (!modesEnabled() || modeHz != modes::kInheritedModeHz) return "needs the M3 120 Hz profile (piano-dpu-modes=120)";
    if (dynamicRefresh) return "macOS owns the rate (piano-dpu-dyn-refresh=1)";
    if (directScanout) return "direct scanout owns the flip path (piano-dpu-direct-scanout)";
    if (panel) return "panel sleep owns display off (piano-dpu-panel)";
    return nullptr;
  }

  bool modesEnabled() const { return modeHz && !refresh && refreshDb; }
  bool wanted() const { return refresh || modesEnabled() || pcc || panel || nightShift; }
  bool allowsIdleBits(unsigned bits) const { return !presentationRefresh || !(bits & ~idle::kBitDark); }
  // G4 (2026-12-02): the panel route is fixed, so the DP arena may lease beside it: either the mode path is off, or the inherited
  // 120 Hz profile (piano-dpu-modes=120 — a read-only DSI timing shadow, never a reprogram; panel sleep never moves the panel route).
  // A rate reprogram (refresh/dyn-refresh, a 60/144 mode) moves the panel's clocks and translations and still refuses DP
  // (DpuDpScanout.h's contract).
  bool fixedPanel() const { return !refresh && !dynamicRefresh && (modeHz == 0 || modeHz == modes::kInheritedModeHz); }
};

template <class ReadNumber, class ReadString>
SliceArgs readStartupArgs(ReadNumber readNumber, ReadString readString)
{
  const auto argNumber = [&](const char *name, uint32_t fallback, uint32_t lo, uint32_t hi) {
    uint32_t v = fallback;
    if (!readNumber(name, &v, sizeof v)) v = fallback;
    return v < lo ? lo : v > hi ? hi : v;
  };
  SliceArgs args;
  args.level = argNumber("piano-dpu", pianoboot::kDefaultDpuLevel, 0, 100);
  char s[32] = {};
  const bool legacyRefresh = readString("piano-dpu-refresh", s, sizeof s) && strcmp(s, "0") != 0;
  if (legacyRefresh) {
    if (!strcmp(s, "auto")) args.refresh = kRefreshAuto;
    else if (!strcmp(s, "plan")) args.refresh = kRefreshPlan;
    else if (!strcmp(s, "60")) args.refresh = 60;
    else if (!strcmp(s, "120")) args.refresh = 120;
  }
  const unsigned refreshDb = argNumber("piano-dpu-refresh-db", 1, 0, UINT32_MAX);
  args.refreshDb = refreshDb > 2 ? 2 : refreshDb;
  // absent default 120 (the installed fixed rate); explicit 0 still means no mode switching (bootModeHz(0) = 0)
  args.modeHz = modes::bootModeHz(argNumber("piano-dpu-modes", 120, 0, UINT32_MAX));
  const unsigned direct = argNumber("piano-dpu-direct-scanout", kPianoDpuDirectDefault, 0, UINT32_MAX);
  const bool builtin = argNumber("native-gop-display-builtin", 1, 0, UINT32_MAX) == 1;
  const unsigned dynamic = argNumber("piano-dpu-dyn-refresh", builtin ? 1 : 0, 0, UINT32_MAX);
  const bool pair = dynamic == 1 && args.modeHz == modes::kInheritedModeHz && args.modesEnabled();
  args.dynamicRefresh = pair && !builtin && !legacyRefresh && refreshDb <= 2;
  args.presentationRefresh = pair && builtin;
  args.directScanout = pianoDpuDirectEnabled(direct, args.refresh == kRefreshAuto, !builtin && dynamic == 1,
                                            argNumber("piano-dp-stream", 0, 0, UINT32_MAX));
  args.refreshTest = argNumber("piano-dpu-refresh-test", 0, 0, 1000);
  args.policy.idleMs = argNumber("piano-dpu-refresh-idle", 1000, 100, 60000);
  args.policy.burstSwaps = argNumber("piano-dpu-refresh-burst", 2, 1, 8);
  args.policy.burstWindowMs = argNumber("piano-dpu-refresh-window", 250, 20, 5000);
  args.policy.dwellMs = argNumber("piano-dpu-refresh-dwell", 200, 50, 60000);
  args.pcc = argNumber("piano-dpu-pcc", 0, 0, 2);
  // args governance 2026-12-01: absent native-gop-display-night-shift is the installed 1 (NativeGopDisplay reads the
  // same default); an explicit =0 keeps it off, and the two experiments still share the one PCC.
  uint32_t nightShift = 1;
  readNumber("native-gop-display-night-shift", &nightShift, sizeof nightShift);
  args.nightShift = nightShift == 1;
  if (args.nightShift) args.pcc = 0;   // the two experiments share one PCC
  const unsigned panelArg = argNumber("piano-dpu-panel", 0, 0, UINT32_MAX);
  args.panel = panelArg != 0;
  args.panelTrace = panelArg == 1;
  // m5ab1 closed the host contention of a CMD_MODE_EN left on after the stopped-host wake: video-only is the default since 2026-11-29
  // (=0 restores the combined mode of m5obs3).
  args.panelVideoOnly = argNumber("piano-dpu-panel-video-only", 1, 0, UINT32_MAX) == 1;
  args.panelMode = argNumber("piano-dpu-panel-mode", 1, 0, 15);
  args.ahbVote = argNumber("piano-dpu-ahb-vote", (args.nightShift || args.modesEnabled() || args.panel) && args.level >= 2 ? 1 : 0, 0, 2);
  args.pccEncode = argNumber("piano-dpu-pcc-encode", 1, 0, 1);
  args.pccNegative = argNumber("piano-dpu-pcc-negative", 0, 0, 1);
  memset(s, 0, sizeof s);
  if (readString("piano-dpu-pcc-test", s, sizeof s)) {
    unsigned k = 0, v = 0;
    bool digit = false, ok = true;
    for (const char *c = s;; ++c) {
      if (*c >= '0' && *c <= '9') {
        v = v * 10 + unsigned(*c - '0');
        digit = true;
        if (v > 4000) {
          ok = false;
          break;
        }
      } else if (*c == ',' || !*c) {
        ok &= digit && k < 3;
        if (ok) args.pccTestMilli[k++] = int32_t(v);
        v = 0;
        digit = false;
        if (!*c) break;
      } else {
        ok = false;
        break;
      }
    }
    args.pccTest = ok && k == 3;
  }
  args.panelEngines = argNumber("piano-dpu-panel-engines", 1, 0, 1);
  args.panelHs = argNumber("piano-dpu-panel-hs", 0, 0, 1);
  args.panelTest = argNumber("piano-dpu-panel-test", 0, 0, 1000);
  // The idle refresh: an invalid rate keeps the default (the sysctls refuse one with EINVAL).
  args.idle.bits = argNumber("piano-dpu-idle-refresh", 0, 0, idle::kBitsAll);
  if (args.presentationRefresh) args.idle.bits &= idle::kBitDark;
  const unsigned idleHz = argNumber("piano-dpu-idle-hz", args.idle.idleHz, 0, UINT32_MAX);
  if (idle::validRate(idleHz)) args.idle.idleHz = idleHz;
  const unsigned darkHz = argNumber("piano-dpu-idle-dark-hz", args.idle.darkHz, 0, UINT32_MAX);
  if (idle::validRate(darkHz)) args.idle.darkHz = darkHz;
  args.idle.idleMs = argNumber("piano-dpu-idle-ms", args.idle.idleMs, idle::kMinIdleMs, idle::kMaxIdleMs);
  args.idle.deepMs = argNumber("piano-dpu-idle-deep-ms", args.idle.deepMs, 0, idle::kMaxDeepMs);
  return args;
}

}  // namespace pianodpu::slices
