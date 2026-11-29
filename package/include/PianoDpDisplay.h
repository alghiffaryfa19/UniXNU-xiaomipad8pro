// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "PianoDriverDefaults.h"
#include "PianoDpTiming.h"

namespace pianodpd {

constexpr char kBootArg[] = "piano-dpu-dp";
constexpr char kScanoutFunction[] = "PianoDpuDpScanout";
constexpr char kHeadFunction[] = "NativeGopDisplayDpHead";
constexpr char kSubmitFunction[] = "PianoDpSubmit";
constexpr char kStreamArg[] = "piano-dp-stream";
constexpr uint32_t kVersion = 3;

constexpr bool enabled(uint32_t arg) { return arg == 1; }

enum class Stream : uint32_t { off, pattern, desktop };

constexpr bool streamRequested(uint32_t arg)
{
  return arg == uint32_t(Stream::pattern) || arg == uint32_t(Stream::desktop);
}

// The stream's boot structure (the IOMFB personality registers at boot). The USB/host-loan/UOR/sleep terms are run-time admissions
// since stage C0 (PianoDp: the lease word, the live sleep gate, machdep.piano_usbc.dp). G4 (2026-12-02): the DP arena coexists with
// the daily primary path — the live 120 Hz panel (piano-dpu-panel=1, piano-dpu-modes=120) and the panel's GOP flip
// (native-gop-display-flip, panel-only, NativeGopDisplay.cpp) stay on; the DP pipes are disjoint (INTF_0/CTL1/LM4+/DMA4-5) and the
// panel's fixed 120 Hz owns the inherited MDP clock (DpuDpKernel's budget). Still off next to any panel-route reprogram:
// piano-dpu-refresh and the external-presentation M3 pair reprogram the panel rate. Direct scanout claims DMA4/5.
template <class Read>
Stream streamProfile(Read arg)
{
  const unsigned stream = arg(kStreamArg, 0);
  const bool hardwarePair = arg("piano-dpu-dyn-refresh", 0) && arg("native-gop-display-builtin", 1) != 1;
  if (!streamRequested(stream) || !enabled(arg(kBootArg, 1)) || arg("piano-dpu", pianoboot::kDefaultDpuLevel) != 2 || arg("piano-dpu-flip", 4) != 4 ||
      arg("piano-dpu-smmu", 3) != 3 || arg("piano-dp", pianoboot::kDefaultDpLevel) != 2 || arg("piano-dp-train", 1) != 1 ||
      arg("piano-dp-live", 1) != 1 || arg("piano-dp-fake", 0) || arg("piano-dp-fake-boot", 0) ||
      arg("piano-dpu-refresh", 0) || hardwarePair || arg("piano-dpu-direct-scanout", 0))
    return Stream::off;
  return Stream(stream);
}

constexpr unsigned kBufferSlots = 2;

// From the validated sink EDID. Generation is a nonzero, increasing session
// number, including after retrain on the same attachment. Timing ID is local
// to this generation. The first publisher exposes one admitted RGB8 SST mode.
struct Sink {
  uint16_t manufacturer = 0, product = 0, widthMm = 0, heightMm = 0;
  uint32_t serial = 0;
  uint8_t week = 0;
  uint16_t year = 0;
  struct Name {
    char text[14]{};
    constexpr bool operator==(const Name &) const = default;
  } name{};
  constexpr bool operator==(const Sink &) const = default;
};

struct Head {
  uint64_t generation = 0;
  Sink sink;
  pianodp::DpExternalTiming mode{};
  uint32_t timingId = 0;
  uint32_t frame = 0;    // INTF_0 counter, modulo 2^32
  uint8_t frontSlot = 0; // only the other slot may be written by the producer
};

enum class Action : uint32_t { query, connect, present, disconnect };
enum class Result : uint32_t { offline, ok, stale, busy, mode, resources, budget, backend, held };

// Borrowed kernel RAM for one synchronous submit. The caller owns the
// composed pixels until return. DPU copies into its inactive wired slot.
struct Pixels {
  const void *address = nullptr;
  uint32_t stride = 0, bytes = 0;
};

struct Request {
  uint32_t size = sizeof(Request), version = kVersion;
  Action action = Action::query;
  uint64_t generation = 0;
  uint8_t slot = 0;
  Result result = Result::offline;
  Head head;
};

constexpr bool valid(const Request &request)
{
  return request.size == sizeof(Request) && request.version == kVersion;
}

}  // namespace pianodpd
