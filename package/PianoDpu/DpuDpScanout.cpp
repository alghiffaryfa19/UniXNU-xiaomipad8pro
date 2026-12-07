// SPDX-License-Identifier: GPL-2.0-or-later
#include "DpuDpScanout.h"
#include "DpuBandwidth.h"
#include "DpuSmmu.h"
#include "DpuSurvey.h"
#include "../PianoDp/DpExternalModes.h"

namespace pianodpu::dp {

using pianodpd::Result;

namespace {

constexpr uint32_t bit(unsigned i) { return 1u << i; }
constexpr uint32_t ctl(unsigned i) { return kCtlBase + i * kCtlStride; }
constexpr uint32_t lm(unsigned i) { return kLmBase + i * kLmStride; }
constexpr uint32_t intf(unsigned i) { return kIntfBase + i * kIntfStride; }
constexpr uint32_t pack(uint32_t hi, uint32_t lo) { return hi << 16 | lo; }
constexpr uint64_t roundUp(uint64_t n, uint64_t d) { return n / d + (n % d != 0); }
constexpr uint32_t kIntfDp = intf(kDpIntf);
constexpr uint32_t kDpInterfaces = bit(0) | bit(3); // DP0 SST and its MST companion
constexpr uint32_t kPanelInterfaces = bit(1) | bit(2), kPanelMixers = bit(0) | bit(1);
constexpr unsigned kPanelMixerCount = 2;
constexpr unsigned kDpDmaFirst = 8;                // kPipes indices for DMA4/5
constexpr uint64_t kCatalogMaxAverageBps = 28500000000ull; // 28,500,000 kB/s, SM8750 max_bw_high
constexpr uint64_t kMinDramPeakBps = 800000000;
constexpr uint32_t kMaxMdpHz = 575000000;
constexpr uint32_t kMdpOppHz[] = {156000000, 207000000, 337000000, 417000000, 532000000, kMaxMdpHz};
constexpr unsigned kPolls = 120, kPollUs = 1000;
constexpr uint32_t kNoSource = 0xc0c0;
static_assert(kPipes[kDpDmaFirst].id == 4 && kPipes[kDpDmaFirst + 1].id == 5);
static_assert(kIntfDp == 0x34000 && kModes[1].hz == 120);

uint32_t mdpOpp(uint32_t minHz)
{
  for (uint32_t hz : kMdpOppHz)
    if (hz >= minHz) return hz;
  return 0;
}

bool validAxis(const pianodp::DpExternalAxis &a)
{
  return a.active && a.syncWidth && a.total == uint32_t(a.active) + a.syncWidth + a.backPorch + a.frontPorch;
}

bool makeTiming(const Connection &c, Plan &p)
{
  const auto &t = c.mode;
  const auto &h = t.horizontal;
  const auto &v = t.vertical;
  const uint32_t framePixels = uint32_t(h.total) * v.total;
  const unsigned vblank = unsigned(v.syncWidth) + v.backPorch + v.frontPorch;
  // SM8750 DP0 uses wide bus for RGB8. Horizontal intervals in the shifted
  // raster must be exactly representable in two-pixel ticks.
  if (!validAxis(h) || !validAxis(v) || h.active > 3840 || v.active > 2160 ||
      ((h.active | h.total | h.syncWidth) & 1u) || vblank < 24 ||
      t.pixelHz % 1000 || t.pixelHz > pianodp::kDpExternalMaxPixelKhz * 1000 ||
      t.pixelHz < uint64_t(framePixels) * 30 || t.pixelHz > uint64_t(framePixels) * 60 ||
      t.refresh16_16 != ((uint64_t(t.pixelHz) << 16) + framePixels / 2) / framePixels ||
      c.link.rateKhz > pianodp::kPianoDpMaxRateKhz)
    return false;
  const pianodp::DpTiming wire{t.pixelHz / 1000u,
    h.active, uint16_t(h.total - h.active), h.frontPorch, h.syncWidth,
    v.active, uint16_t(vblank), v.frontPorch, v.syncWidth, h.positiveSync, v.positiveSync};
  if (!pianodp::computeDpMsaTu(wire, c.link, p.stream)) return false;

  // The link uses the EDID porches. INTF_0 moves the front porches to the
  // back, then counts horizontal intervals at half the stream pixel rate.
  const uint32_t clocks = h.total / 2;
  const uint32_t start = (h.total - h.active) / 2;
  const uint32_t vstart = vblank * clocks + start;
  const uint32_t period = v.total * clocks;
  p.timing = {pack(clocks, h.syncWidth / 2), period, v.syncWidth * clocks,
              pack(clocks - 1, start), vstart, period - 1, period + start - 1,
              uint32_t(!h.positiveSync) | (uint32_t(!v.positiveSync) << 1)};
  p.width = h.active;
  p.height = v.active;
  return true;
}

bool choosePipeline(const Occupancy &busy, Plan &p)
{
  if (busy.intf & kDpInterfaces) return false;
  auto &path = p.path;
  // CTL0 is also reserved when the boot panel is temporarily disabled.
  for (path.ctl = 1; path.ctl < kCtlCount && (busy.ctl & bit(path.ctl)); ++path.ctl) {}
  if (path.ctl == kCtlCount) return false;
  path.count = p.width > kMaxMixerWidth ? 2 : 1;
  // Prefer the catalog's DSPP-free pairs. Reserve the shared merge and both
  // PP routes even in single-mixer mode so its sibling cannot be affected.
  for (path.firstLm = 4; path.firstLm < kLmCount; path.firstLm += 2) {
    path.merge = path.firstLm / 2;
    if (!((busy.lm | busy.pp) & (3u << path.firstLm)) && !(busy.merge & bit(path.merge))) break;
  }
  if (path.firstLm == kLmCount) return false;

  unsigned count = 0;
  // Panel flip/overlay may use VIG0..3 and DMA0..3. DMA4/5 also support
  // ordinary linear scanout and are excluded by DpuOverlayPlan.h.
  for (unsigned i = kDpDmaFirst; i < kPipeCount && count < path.count; ++i)
    if (!(busy.fetch & bit(kPipes[i].activeBit))) path.pipe[count++] = i;
  return count == path.count;
}

bool makeVote(const Connection &c, const Budget &b, Plan &p)
{
  const uint64_t pixelHz = c.mode.pixelHz;
  const uint32_t htotal = c.mode.horizontal.total, vtotal = c.mode.vertical.total;
  const uint32_t vblank = vtotal - p.height;
  const uint64_t fetch = uint64_t(p.width) * pixelHz * 4;

  auto &v = p.vote;
  v.activeBps = roundUp(fetch * p.height, uint64_t(htotal) * vtotal);
  // Unity-scale fetch during active lines plus short-blanking prefill and the
  // catalog's 20% bandwidth margin. The entire V blank precedes active data
  // in the wide-bus timing engine.
  const uint32_t prefill = vblank < 35 ? 35 : vblank;
  v.addedAverageBps = roundUp(fetch * 120 * prefill, uint64_t(htotal) * 100 * vblank);
  v.dpPixelHz = c.mode.pixelHz / 2;
  const uint32_t mdp = uint32_t(roundUp(uint64_t(p.width) * pixelHz * 105, uint64_t(htotal) * 100));
  v.minimumMdpHz = mdpOpp(mdp);

  const uint64_t ceiling = b.maxAverageBps < kCatalogMaxAverageBps ? b.maxAverageBps : kCatalogMaxAverageBps;
  // Peak is max-aggregated per path. The provider applies the DDR/ICC
  // contribution while preserving the inherited MDP rate and MMCX corner.
  const uint64_t dpPeak = v.addedAverageBps > kMinDramPeakBps ? v.addedAverageBps : kMinDramPeakBps;
  v.aggregatePeakBps = b.reservedPeakBps > dpPeak ? b.reservedPeakBps : dpPeak;
  if (b.reservedAverageBps < uint64_t(modes::scanoutAvgKBps(kModes[1])) * 1000 ||
      b.reservedPeakBps < kSplashPeakKBps * 1000 ||
      b.reservedAverageBps > ceiling || v.addedAverageBps > ceiling - b.reservedAverageBps ||
      v.aggregatePeakBps > b.maxPeakBps || !v.minimumMdpHz || v.minimumMdpHz > b.inheritedMdpHz ||
      b.inheritedMdpHz > b.maxMdpHz || b.inheritedMdpHz > kMaxMdpHz)
    return false;
  v.aggregateAverageBps = b.reservedAverageBps + v.addedAverageBps;
  return true;
}

bool validFrame(Frame f, const Plan &p)
{
  return f.stride >= p.width * 4 && f.stride <= UINT16_MAX && !(f.stride & 63u) &&
         f.mappedBytes <= kMaxPages * kDmaPage && uint64_t(f.stride) * p.height <= f.mappedBytes;
}

uint32_t fetchMask(const Pipeline &path)
{
  uint32_t fetch = 0;
  for (unsigned i = 0; i < path.count; ++i) fetch |= bit(kPipes[path.pipe[i]].activeBit);
  return fetch;
}

}  // namespace

Result plan(const Connection &c, const Occupancy &busy, const Budget &budget, Plan &out)
{
  out = {};
  if (!c.sink.manufacturer || !makeTiming(c, out)) return Result::mode;
  // A pipe reserved to another owner (the cursor plane's) is as taken as one a CTL routes.
  Occupancy taken = busy;
  taken.fetch |= budget.reservedFetch;
  if (!choosePipeline(taken, out)) return Result::resources;
  if (!makeVote(c, budget, out)) return Result::budget;
  return Result::ok;
}

bool Backend::valid() const
{
  return current && inspect && read && write && barrier && delayUs && acquire && prepareFrame &&
         sendVideo && idle && retireFrames && release;
}

Result Scanout::inspect(Occupancy &busy) const
{
  for (unsigned i = 0; i < kCtlCount; ++i) {
    const uint32_t b = ctl(i);
    const uint32_t interfaces = read(b + kCtlIntfActive), layers = read(b + kCtlLayerActive);
    const uint32_t fetch = read(b + kCtlFetchActive), pipes = read(b + kCtlPipeActive);
    const uint32_t merge = read(b + kCtlMerge3dActive), pending = read(b + kCtlFlush);
    const uint32_t wb = read(b + kCtlWbActive), cwb = read(b + kCtlCwbActive);
    const uint32_t dsc = read(b + kCtlDscActive), cdm = read(b + kCtlCdmActive);
    const uint32_t master = read(b + kCtlIntfMaster), reset = read(b + kCtlSwReset);
    if (interfaces > 0xf || master > 0xf || layers > 0xff || merge > 0x3f || fetch == UINT32_MAX ||
        pipes == UINT32_MAX || pending == UINT32_MAX || wb == UINT32_MAX || cwb == UINT32_MAX ||
        dsc == UINT32_MAX || cdm == UINT32_MAX || reset == UINT32_MAX)
      return Result::backend;
    // Require the firmware's bonded CTL0 and LM0/1 route before leasing any
    // resources. A parked or unrecognised panel route may be restored later.
    if ((i == 0 && (interfaces != kPanelInterfaces || master != bit(1) || layers != kPanelMixers ||
                    reset || (read(b + kCtlTop) & bit(17)))) ||
        (i != 0 && ((interfaces | master) & kPanelInterfaces)))
      return Result::resources;
    if (interfaces || master || layers || fetch || pipes || merge || pending || wb || cwb || dsc || cdm || reset) busy.ctl |= bit(i);
    busy.intf |= interfaces | master;
    busy.lm |= layers;
    busy.pp |= layers; // fixed LM[n] -> PP[n]
    busy.fetch |= fetch | pipes;
    busy.merge |= merge;
    // Pending SSPP flushes count as reservations even if their active bit is still clear.
    for (const auto &p : kPipes)
      if (pending & bit(p.flushBit)) busy.fetch |= bit(p.activeBit);
    for (unsigned j = 0; j < kLmCount; ++j)
      if (pending & bit(kLmFlushBit[j])) busy.lm |= bit(j);
    if (pending & bit(23)) {
      const uint32_t mask = read(b + kCtlMerge3dFlush);
      if (mask > 0x3f) return Result::backend;
      busy.merge |= mask;
    }
    if (pending & bit(31)) {
      const uint32_t mask = read(b + kCtlIntfFlush);
      if (mask > 0xf) return Result::backend;
      busy.intf |= mask;
    }
  }
  // A primary LM may still name a pipe whose CTL bits are transitioning.
  for (unsigned i = 0; i < kPanelMixerCount; ++i) {
    for (unsigned stage = 0; stage <= kLmStages; ++stage) {
      const uint32_t offset = stage ? lmStage(stage - 1) + kLmFgSrcSel : kLmBgSrcSel;
      const uint32_t sources = read(lm(i) + offset);
      if (sources == UINT32_MAX) return Result::backend;
      for (unsigned entry = 0; entry < 2; ++entry) {
        const int pipe = stagedPipe(sources, entry, nullptr);
        if (pipe >= 0) busy.fetch |= bit(kPipes[pipe].activeBit);
      }
    }
  }
  // Dormant or transitioning INTFs can be bound with no CTL yet visible.
  for (unsigned i = 0; i < kIntfCount; ++i) {
    const uint32_t b = intf(i);
    const uint32_t en = read(b + kIntfEn), status = read(b + kIntfStatus), mux = read(b + kIntfMux);
    if (en == UINT32_MAX || status == UINT32_MAX || mux == UINT32_MAX) return Result::backend;
    if ((kPanelInterfaces & bit(i)) && (!(en & status & 1u) || (mux & 0xf) != i - 1)) return Result::resources;
    if ((en | status) & 1u) busy.intf |= bit(i);
    if ((busy.intf & bit(i)) && (mux & 0xf) < kLmCount) busy.pp |= bit(mux & 0xf);
  }
  // Both DP interfaces share DP0 link state. A CTL/INTF snapshot plus the
  // caller's reservations is required even for a single-mixer mode.
  return Result::ok;
}

void Scanout::saveMixers()
{
  for (unsigned i = 0; i < active.path.count; ++i) {
    const uint32_t m = lm(active.path.firstLm + i);
    for (unsigned w = 0; w < kMixerWords; ++w) {
      const uint32_t found = read(m + kMixerSavedRegs[w]);
      // An unavailable word stays marked: the connect fails before anything is staged, the unwind neither writes nor checks it.
      mixer[i][w] = found;
      writeFailed |= found == UINT32_MAX;
    }
  }
}

void Scanout::stage()
{
  const auto &p = active.path;
  const uint32_t w = active.width / p.count;
  const uint32_t size = pack(active.height, w);
  for (unsigned i = 0; i < p.count; ++i) {
    const auto &pipe = kPipes[p.pipe[i]];
    const uint32_t s = pipe.base, m = lm(p.firstLm + i);
    // Linear B,G,R,X memory, opaque RGB, rect 0 with no scaling or UBWC. The op mode's override and the
    // software pixel extension (no repeat, no fetch, the source size as its window) as every reference
    // format setup and the panel's live DMA4 cursor program them.
    write(s + kMultirect, 0);
    write(s + kOpMode, kPipeOpMode);
    write(s + kSrcFormat, kPipeFormat);
    write(s + kUnpack, kPipeUnpack);
    for (uint32_t ext : kPipePixelExt) {
      write(s + ext, 0);
      write(s + ext + 4, 0);
      write(s + ext + 8, size);
    }
    write(s + kSrcSize, size);
    write(s + kSrcXy, i * w);
    write(s + kOutSize, size);
    write(s + kOutXy, 0);
    // The right mixer of a pair keeps every other op-mode bit as found.
    const uint32_t opMode = mixer[i][kMixerWords - 1];
    write(m + kLmOpMode, (opMode == UINT32_MAX ? 0 : opMode & ~bit(31)) | (i ? bit(31) : 0));
    write(m + kLmOutSize, size);
    // The base stage blends nothing. The pipe sits on the first numbered stage, opaque; the stages above it carry nothing.
    write(m + kLmBgSrcSel, kNoSource);
    for (unsigned stage = 0; stage < kLmStages; ++stage) write(m + lmStage(stage) + kLmFgSrcSel, kNoSource);
    write(m + lmStage(0) + kLmFgSrcSel, (kNoSource & 0xff00u) | pipe.id);
    write(m + lmStage(0) + kLmBlendOp, kPipeStageBlend);
    write(m + lmStage(0) + kLmConstAlpha, kPipeStageAlpha);
  }

  const auto &t = active.timing;
  write(kIntfDp + kIntfHsyncCtl, t.hsync);
  write(kIntfDp + kIntfVsyncPeriod, t.period);
  write(kIntfDp + kIntfVsyncWidth, t.pulse);
  write(kIntfDp + kIntfDispHctl, t.hctl);
  write(kIntfDp + kIntfActHctl, t.hctl);
  write(kIntfDp + kIntfDispVStart, t.vstart);
  write(kIntfDp + kIntfDispVEnd, t.vend);
  write(kIntfDp + kIntfActVStart, t.vstart);
  write(kIntfDp + kIntfActVEnd, t.activeVend);
  write(kIntfDp + kIntfBorder, 0);
  write(kIntfDp + kIntfUnderflowColor, 0xff);
  write(kIntfDp + kIntfHsyncSkew, 0);
  write(kIntfDp + kIntfPolarity, t.polarity);
  write(kIntfDp + kIntfCountEn, 3);
  write(kIntfDp + kIntfConfig, bit(29) | bit(30));
  write(kIntfDp + kIntfConfig2, bit(0) | bit(4));
  write(kIntfDp + kIntfDataHctl, t.hctl);
  write(kIntfDp + 0x068, 0);           // ACTIVE_DATA_HCTL
  write(kIntfDp + kIntfPanelFormat, 0x213f);
  route(true);
}

void Scanout::restoreMixers()
{
  // The two source selects end at "none" (never a stale staging: the pipe's address is cleared with them); the blend op, the
  // constant alpha and the op mode return word for word as they were found.
  static_assert(kMixerWords == 5, "the saved mixer words: base select, stage select, blend op, constant alpha, op mode");
  for (unsigned i = 0; i < active.path.count; ++i) {
    const uint32_t m = lm(active.path.firstLm + i);
    write(m + kLmBgSrcSel, kNoSource);
    write(m + lmStage(0) + kLmFgSrcSel, kNoSource);
    for (unsigned w = 2; w < kMixerWords; ++w)
      if (mixer[i][w] != UINT32_MAX) write(m + kMixerSavedRegs[w], mixer[i][w]);
  }
}

void Scanout::route(bool enable)
{
  const auto &p = active.path;
  const uint32_t c = ctl(p.ctl);
  const uint32_t lanes = p.count == 2 ? 3 : 1;
  const uint32_t fetch = fetchMask(p);
  const uint32_t merge = kMerge3dBase[p.merge];
  write(merge, 0);
  write(merge + 4, enable && p.count == 2 ? 3 : 0); // H_ROW_INT
  write(kIntfDp + kIntfMux, muxFlags | (enable ? p.firstLm : 0xf));
  write(c + kCtlTop, enable ? 0xf0000000 : 0);
  write(c + kCtlIntfActive, enable ? bit(kDpIntf) : 0);
  write(c + kCtlIntfMaster, enable ? bit(kDpIntf) : 0);
  write(c + kCtlMerge3dActive, enable && p.count == 2 ? bit(p.merge) : 0);
  write(c + kCtlLayerActive, enable ? lanes << p.firstLm : 0);
  write(c + kCtlFetchActive, enable ? fetch : 0);
  write(c + kCtlPipeActive, enable ? fetch : 0);
}

void Scanout::stageFrame(unsigned slot, const Frame &frame)
{
  for (unsigned i = 0; i < active.path.count; ++i) {
    const uint32_t s = kPipes[active.path.pipe[i]].base;
    write(s + kSrc0Addr, slotIova(slot));
    write(s + kYStride0, frame.stride);
  }
}

bool Scanout::flush(bool full)
{
  const auto &p = active.path;
  const uint32_t c = ctl(p.ctl);
  uint32_t bits = bit(17);
  for (unsigned i = 0; i < p.count; ++i)
    bits |= bit(kPipes[p.pipe[i]].flushBit);
  if (full) {
    bits |= bit(31) | bit(23);
    write(c + kCtlIntfFlush, bit(kDpIntf));
    write(c + kCtlMerge3dFlush, bit(p.merge));
    for (unsigned i = 0; i < p.count; ++i) bits |= bit(kLmFlushBit[p.firstLm + i]);
  }
  io.barrier(io.context);
  for (unsigned attempt = 0; attempt < 3; ++attempt) {
    if (writeFailed || !current()) return false;
    write(c + kCtlFlush, bits);
    io.barrier(io.context);
    if (writeFailed) return false;
    if (full) return true; // the initial flush is submitted with timing stopped
    const uint32_t pending = read(c + kCtlFlush);
    if (pending == UINT32_MAX) return false;
    if ((pending & bits) == bits) return true;
    // A flush at the frame boundary may clear before the first read.
    // Reissue the same target before assuming the next zero is its latch.
    io.delayUs(io.context, kPollUs);
  }
  return false;
}

bool Scanout::latch(unsigned slot, const Frame &next, uint32_t &frame) const
{
  bool sawFlushedFrame = false;
  uint32_t before = 0;
  for (unsigned i = 0; i < kPolls && current(); ++i) {
    const uint32_t status = read(kIntfDp + kIntfStatus);
    uint32_t sample;
    if (status != UINT32_MAX && (status & 1u) && read(ctl(active.path.ctl) + kCtlFlush) == 0 &&
        io.read(io.context, kIntfDp + kIntfFrameCount, sample)) {
      const uint32_t advance = sample - before;
      if (sawFlushedFrame && advance && advance < 0x80000000u) {
        // Observe a frame boundary after the flush cleared before reusing
        // the previous slot. Read back both SSPPs on a split path.
        for (unsigned j = 0; j < active.path.count; ++j) {
          const uint32_t s = kPipes[active.path.pipe[j]].base;
          if (read(s + kSrc0Addr) != slotIova(slot) || read(s + kYStride0) != next.stride) return false;
        }
        frame = sample;
        return current();
      }
      sawFlushedFrame = true;
      before = sample;
    } else {
      sawFlushedFrame = false;
    }
    io.delayUs(io.context, kPollUs);
  }
  return false;
}

bool Scanout::stopTiming() const
{
  for (unsigned i = 0; i < kPolls; ++i) {
    if (read(kIntfDp + kIntfEn) == 0 && !(read(kIntfDp + kIntfStatus) & 1u)) return true;
    io.delayUs(io.context, kPollUs);
  }
  return false;
}

Result Scanout::unwind(Result error)
{
  revoke();
  if (state == State::staged) {
    if (!io.retireFrames(io.context, epoch)) return Result::held;
    state = State::retired;
  }
  if (state == State::retired) {
    if (videoAttempted && !io.idle(io.context, epoch)) return Result::held;
    videoAttempted = false;
    writeFailed = false;
    write(kIntfDp + kIntfEn, 0);
    io.barrier(io.context);
    if (writeFailed || !stopTiming()) return Result::held;
    state = State::stopped;
  }
  if (state == State::stopped) {
    // Exclusive CTL, after timing/fetch quiesced. Reset only this CTL.
    writeFailed = false;
    write(ctl(active.path.ctl) + kCtlSwReset, 1);
    io.barrier(io.context);
    if (writeFailed) return Result::held;
    unsigned retries = kPolls;
    while (read(ctl(active.path.ctl) + kCtlSwReset) && --retries) io.delayUs(io.context, kPollUs);
    if (!retries) return Result::held;
    route(false);
    restoreMixers();
    for (unsigned i = 0; i < active.path.count; ++i) write(kPipes[active.path.pipe[i]].base + kSrc0Addr, 0);
    io.barrier(io.context);
    const uint32_t c = ctl(active.path.ctl);
    if (writeFailed || read(kIntfDp + kIntfMux) != (muxFlags | 0xfu) || read(c + kCtlIntfActive) || read(c + kCtlIntfMaster) ||
        read(c + kCtlLayerActive) || read(c + kCtlPipeActive) || read(c + kCtlFetchActive) ||
        read(c + kCtlMerge3dActive) || read(c + kCtlFlush))
      return Result::held;
    for (unsigned i = 0; i < active.path.count; ++i) {
      const uint32_t m = lm(active.path.firstLm + i);
      if (read(m + kLmBgSrcSel) != kNoSource || read(m + lmStage(0) + kLmFgSrcSel) != kNoSource ||
          read(kPipes[active.path.pipe[i]].base + kSrc0Addr))
        return Result::held;
      for (unsigned w = 2; w < kMixerWords; ++w)
        if (mixer[i][w] != UINT32_MAX && read(m + kMixerSavedRegs[w]) != mixer[i][w]) return Result::held;
    }
    state = State::unbound;
  }
  if (!io.release(io.context, epoch, state == State::unbound)) return Result::held;
  state = State::free;
  info = {};
  for (auto &row : mixer)
    for (auto &word : row) word = 0;
  io = {};
  return error;
}

Result Scanout::connect(uint64_t generation, const Connection &c, const Backend &backend)
{
  if (ownsLease()) return Result::busy;
  if (!generation || generation <= epoch) return Result::stale;
  if (!backend.valid()) return Result::backend;
  io = backend;
  Occupancy busy;
  Budget budget;
  if (!io.current(io.context, generation)) {
    io = {};
    return Result::stale;
  }
  const Result observed = io.inspect(io.context, busy, budget) ? inspect(busy) : Result::backend;
  if (observed != Result::ok) {
    io = {};
    return observed;
  }
  const Result admit = plan(c, busy, budget, active);
  if (admit != Result::ok) {
    io = {};
    return admit;
  }
  if (!io.current(io.context, generation)) {
    io = {};
    return Result::stale;
  }
  epoch = generation;
  state = State::acquired;
  Frame first;
  if (!io.acquire(io.context, epoch, active)) return unwind(current() ? Result::backend : Result::stale);
  if (!current()) return unwind(Result::stale);
  const bool prepared = io.prepareFrame(io.context, epoch, 0, first);
  if (!current()) return unwind(Result::stale);
  if (!prepared || !validFrame(first, active)) return unwind(Result::backend);

  // Recheck after the provider has voted and wired the frame. Newly claimed
  // resources require a new transaction. The provider keeps these resources
  // reserved against other DPU owners through release.
  Occupancy verified = busy;
  const Result rechecked = inspect(verified);
  if (rechecked != Result::ok) return unwind(rechecked);
  const auto &p = active.path;
  if ((verified.ctl & bit(p.ctl)) || (verified.intf & kDpInterfaces) ||
      ((verified.lm | verified.pp) & (3u << p.firstLm)) || (verified.merge & bit(p.merge)) ||
      (verified.fetch & fetchMask(p)))
    return unwind(Result::resources);
  const uint32_t mux = read(kIntfDp + kIntfMux);
  if (mux == UINT32_MAX) return unwind(Result::backend);
  if (!current()) return unwind(Result::stale);

  muxFlags = mux & ~0xfu;
  state = State::staged;
  writeFailed = false;
  saveMixers();
  // A mixer word the lease cannot read is one it could not put back: refuse before anything is staged.
  if (writeFailed) return unwind(Result::backend);
  stage();
  stageFrame(0, first);
  if (!flush(true) || !current()) return unwind(current() ? Result::backend : Result::stale);
  write(kIntfDp + kIntfEn, 1);
  io.barrier(io.context);
  if (!current()) return unwind(Result::stale);
  if (writeFailed) return unwind(Result::backend);
  videoAttempted = true;
  uint32_t frame;
  if (!io.sendVideo(io.context, epoch) || !latch(0, first, frame))
    return unwind(current() ? Result::backend : Result::stale);

  info = {epoch, c.sink, c.mode, pianodp::kFirstExternalTimingId, frame, 0};
  state = State::online;
  return Result::ok;
}

Result Scanout::present(uint64_t generation, unsigned slot)
{
  if (generation != epoch || !generation) return Result::stale;
  if (state != State::online) return Result::offline;
  if (!current()) return unwind(Result::stale);
  if (slot >= kSlotCount || slot == info.frontSlot) return Result::busy;
  Frame frame;
  const bool prepared = io.prepareFrame(io.context, epoch, slot, frame);
  if (!current()) return unwind(Result::stale);
  if (!prepared || !validFrame(frame, active)) return Result::backend;
  writeFailed = false;
  stageFrame(slot, frame);
  if (!flush(false) || !latch(slot, frame, info.frame)) return unwind(current() ? Result::backend : Result::stale);
  info.frontSlot = uint8_t(slot);
  return Result::ok;
}

Result Scanout::disconnect(uint64_t generation)
{
  if (!generation || generation != epoch) return Result::stale;
  return ownsLease() ? unwind(Result::ok) : Result::ok;
}

pianodpd::Head Scanout::head()
{
  if (state != State::online || !current()) return {};
  uint32_t frame;
  const uint32_t status = read(kIntfDp + kIntfStatus);
  if (status == UINT32_MAX || !(status & 1u)) return {};
  if (io.read(io.context, kIntfDp + kIntfFrameCount, frame)) info.frame = frame;
  return current() ? info : pianodpd::Head{};
}

}  // namespace pianodpu::dp
