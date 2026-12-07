// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "DpuHw.h"
#include "DpuDpDma.h"
#include "DpuOverlayPlan.h"
#include "../PianoDp/DpLinkTrain.h"

namespace pianodpu::dp {

constexpr unsigned kDpIntf = 0;
constexpr unsigned kMaxMixerWidth = 2560;

// A DP pipe is staged on a mixer's first numbered stage under an opaque blend; the base stage blends nothing. The reference never
// blends at a base stage (its stage offset refuses DPU_STAGE_BASE; maxblendstages excludes the base layer) and the panel's live
// paths stage their pipes the same way. The lease saves these mixer words before staging and restores them on the unwind.
constexpr uint32_t kMixerSavedRegs[] = {kLmBgSrcSel, lmStage(0) + kLmFgSrcSel, lmStage(0) + kLmBlendOp, lmStage(0) + kLmConstAlpha,
                                        kLmOpMode};
constexpr unsigned kMixerWords = sizeof kMixerSavedRegs / sizeof kMixerSavedRegs[0];
// A DMA pipe's linear opaque RGB words: SRC_FORMAT (8 bits per component, four unpacked elements, 32 bpp, linear), the B,G,R,X
// unpack pattern, SRC_OP_MODE's pixel-extension override, and the three SW pixel-extension groups (left/right, top/bottom, requested
// pixels). The same words run the panel's cursor on DMA4 (DpuCursorPlan.h); the reference sets the override in every format setup
// and programs the pixel extension for all pipes.
constexpr uint32_t kPipeFormat = 0x236ff, kPipeUnpack = 0x03020001, kPipeOpMode = 1u << 31;
constexpr uint32_t kPipePixelExt[] = {0x100, 0x110, 0x120};
// The stage's blend: the pipe's pixels, none of what is behind them (the panel's overlay base layer's words, DpuOverlayPlan.h).
constexpr uint32_t kPipeStageBlend = pianodpu::overlay::kOpaqueBlend, kPipeStageAlpha = pianodpu::overlay::kFullForegroundAlpha;

struct Occupancy {
  uint32_t ctl = 0, lm = 0, fetch = 0, pp = 0, merge = 0, intf = 0;
  // fetch uses the CTL_FETCH_PIPE_ACTIVE bit numbering.
};

struct Budget {
  // Current non-DP requirements, including the protected panel floor.
  uint64_t reservedAverageBps = 0, reservedPeakBps = 0;
  uint32_t inheritedMdpHz = 0; // actual core rate, pinned for the lease
  uint64_t maxAverageBps = 0, maxPeakBps = 0;
  uint32_t maxMdpHz = 0;
  // SSPPs another owner holds by configuration, not by a CTL bit (the CTL_FETCH_PIPE_ACTIVE numbering): never chosen for a pipe.
  uint32_t reservedFetch = 0;
};

struct Vote {
  uint64_t activeBps = 0, addedAverageBps = 0, aggregateAverageBps = 0, aggregatePeakBps = 0;
  uint32_t minimumMdpHz = 0, dpPixelHz = 0;
};

struct Connection {
  pianodpd::Sink sink;
  pianodp::DpExternalTiming mode;
  pianodp::DpLink link;
};

struct Pipeline {
  unsigned ctl = 0, firstLm = 0, merge = 0, count = 0, pipe[2]{};
};

struct Timing {
  uint32_t hsync = 0, period = 0, pulse = 0, hctl = 0, vstart = 0, vend = 0, activeVend = 0, polarity = 0;
};

struct Plan {
  Pipeline path;
  Vote vote;
  Timing timing;
  pianodp::DpMsaTu stream;
  uint32_t width = 0, height = 0;
};

struct Frame {
  uint32_t stride = 0, mappedBytes = 0;  // contiguous mapping starting at slotIova(slot), excluding guard pages
};

pianodpd::Result plan(const Connection &, const Occupancy &, const Budget &, Plan &);

// Synchronous worker callbacks. The owner holds the backend and serializes all
// transactions for this engine. The provider keeps MMIO accessible until release
// succeeds, even after HPD drops. No callback may enter this engine recursively.
struct Backend {
  void *context = nullptr;
  bool (*current)(void *, uint64_t) = nullptr;
  // Supply the protected resource reservations and the concurrent vote ceiling.
  // Also attest that MDSS MMIO can be safely read for the subsequent snapshot.
  bool (*inspect)(void *, Occupancy &, Budget &) = nullptr;
  bool (*read)(void *, uint32_t, uint32_t &) = nullptr; // MDP-relative; false on unavailable read
  bool (*write)(void *, uint32_t, uint32_t) = nullptr; // false if the store was skipped
  void (*barrier)(void *) = nullptr;
  void (*delayUs)(void *, unsigned) = nullptr;

  // Reserve the path, including the sibling LM/PP and shared MERGE_3D. The
  // shared vote owner adds the bandwidth contribution. Preserve the inherited
  // MDP rate and the panel's clocks and votes through release. Pin the established
  // SMMU context and map the dedicated slots without changing the panel's
  // translations. Establish PIXEL0 at dpPixelHz, configure P0 from stream and
  // keep mainlink trained. Release must also handle a partial acquire.
  bool (*acquire)(void *, uint64_t, const Plan &) = nullptr;
  // Pin a mapped slot, fence its producer and clean pixels before returning.
  bool (*prepareFrame)(void *, uint64_t, unsigned, Frame &) = nullptr;
  bool (*sendVideo)(void *, uint64_t) = nullptr;
  // Idempotent idle request, also when sendVideo partially failed or HPD fell.
  // Keep PIXEL0 running to allow INTF_0 to stop at the next frame.
  bool (*idle)(void *, uint64_t) = nullptr;
  // Halt the external fetch clients and prove they have drained with timing
  // and link still running. Keep fetch halted through route removal.
  bool (*retireFrames)(void *, uint64_t) = nullptr;
  // Retire pins and mappings, release clocks and vote. False for a staged
  // generation unless its fetch was acknowledged halted and routes removed.
  bool (*release)(void *, uint64_t, bool wasStaged) = nullptr;

  bool valid() const;
};

class Scanout {
 public:
  bool ownsLease() const { return state != State::free; }
  // The SSPPs a staged or online lease routes (one bit per kPipes index): what the cursor plane's request path must not take.
  uint32_t heldPipes() const
  {
    if (state != State::staged && state != State::online) return 0;
    uint32_t mask = 0;
    for (unsigned i = 0; i < active.path.count; ++i) mask |= 1u << active.path.pipe[i];
    return mask;
  }
  pianodpd::Result connect(uint64_t generation, const Connection &, const Backend &);
  pianodpd::Result present(uint64_t generation, unsigned slot);
  pianodpd::Result disconnect(uint64_t generation);
  pianodpd::Head head();
  void revoke() { if (state == State::online) state = State::staged; }

 private:
  enum class State : uint8_t { free, acquired, staged, online, retired, stopped, unbound };
  State state = State::free;
  bool videoAttempted = false;
  bool writeFailed = false;
  uint64_t epoch = 0;
  uint32_t muxFlags = 0;
  Backend io;
  Plan active;
  pianodpd::Head info;
  // Each mixer's base source select, first numbered stage (source, blend op, constant alpha) and op mode as found before the
  // lease staged the pipe (UINT32_MAX: the word could not be read, which refuses the connect before anything is staged). The
  // unwind ends the two selects at "none" and writes the other three back word for word.
  uint32_t mixer[2][kMixerWords]{};

  bool current() const { return io.current(io.context, epoch); }
  pianodpd::Result unwind(pianodpd::Result error);
  uint32_t read(uint32_t reg) const
  {
    uint32_t value;
    return io.read(io.context, reg, value) ? value : UINT32_MAX;
  }
  void write(uint32_t reg, uint32_t value) { writeFailed |= !io.write(io.context, reg, value); }
  pianodpd::Result inspect(Occupancy &) const;
  void saveMixers();
  void stage();
  void restoreMixers();
  void route(bool enable);
  void stageFrame(unsigned slot, const Frame &);
  bool flush(bool full);
  bool latch(unsigned slot, const Frame &, uint32_t &frame) const;
  bool stopTiming() const;
};

}  // namespace pianodpu::dp
