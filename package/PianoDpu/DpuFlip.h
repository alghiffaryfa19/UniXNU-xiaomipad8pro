// SPDX-License-Identifier: GPL-2.0-or-later
// PianoDpu B1b: zero-copy scanout (docs/drivers/dpu.md sections 4.2 and 8). The pipes the boot loader left scanning the boot
// framebuffer (the B1a survey's path) are pointed at another buffer by their source address and stride alone, with one CTL flush; the
// hardware latches the new values at the next frame start (video mode: no START) and CTL_FLUSH reads back 0 for the pipes' bits once
// it did. Below 4 GiB nothing of XNU's: a surface is reached through the DPU's SMMU bank (DpuSmmu.h).
//
// Portable (host tests in tests/dpu_flip_host.cpp): the hardware is an Hw object (the kernel's is in DpuFlip.cpp):
//   uint32_t rd(uint64_t pa); void wr(uint64_t pa, uint32_t v); void barrier()   MDSS/DPU registers (physical addresses)
//   uint32_t smmuRd(uint32_t off); void smmuWr(uint32_t off, uint32_t v)        the apps SMMU (offsets from kSmmu)
//   uint64_t nowUs(); void delayUs(uint32_t); void sleepMs(uint32_t); void sleepLatchPollUs(uint32_t)
//   uint32_t clientVsync() const                  the vsync bits a PianoDpuVblank client owns (0: none)
//   void vsyncArm(); bool waitVsync(uint32_t us)   the vsync wake-up (true: the interrupt woke it; polled: false after ~1 ms)
//   void attachIrq()                                the MDSS SPI's handler (serviceIrq), once, after setup() found the line low
//   bool irqLive(); void irqMiss(); void irqDelivered(); uint32_t takeIrqBits()   the SPI's state, the status bits its handler cleared
//   uint64_t irqCount()                             the SPI's entries so far (for the summary)
//   void clean(const void *p, size_t n)            the CPU caches over [p, p + n) to the point of coherency (the tables)
//   bool allocTables(uint64_t **cpu, uint64_t *pa); bool allocGuard(uint64_t *pa)
//   uint64_t surfaceLength(const PianoDpuFlipRequest &)                         the memory's length
//   bool surfaceBackingCurrent(const PianoDpuFlipRequest &)                    the surface still uses this descriptor
//   bool surfaceMap(const PianoDpuFlipRequest &, uint64_t *pages, unsigned max, unsigned *count, void **cookie, const char **why)
//                                                prepared (wired), listed as 4 KiB pages, the clean alias made
//   bool surfaceClean(void *cookie, uint64_t offset, uint64_t bytes)             legacy clean through the alias
//   uint32_t surfaceCacheMode(void *cookie)                                      IOSurface allocation mode (0 if unknown)
//   CleanPages surfaceAttributes(const uint64_t *pages, unsigned count)           physical attributes of a page list or PTEs
//   bool surfaceCleanPhysical(const uint64_t *ptes, uint64_t offset, uint64_t bytes)  PoC clean through the DRAM aperture
//   void surfaceRelease(void *cookie)
//   bool testBuffer(uint64_t *pages, unsigned max, unsigned *count, void **cookie)   level 3's 3200x2136 pattern, drawn and cleaned
//   void note(const char *fmt, ...)                 one "PianoDpu: ..." line
// Every entry point is called with the caller's lock held (one flip at a time).
//
// Safety (any one of them puts the boot framebuffer back and turns flips off for the boot; the caller copies from then on): a latch
// that does not come within piano-dpu-latch ms, an SMMU fault (FSR) seen at a latch or by the watch, an underrun (TOP INTR 26/28)
// seen at a latch or by the watch. The revert points the pipes at the boot framebuffer and waits for that latch; only once it
// latched is the translation put back as found and the surfaces let go (with a pipe that may still fetch a window, the window and its
// memory stay: translation off would turn its IOVA into a physical address).
#pragma once
#include <stdint.h>
#include <stddef.h>
#ifdef KERNEL
#include <libkern/libkern.h>   // snprintf
#else
#include <stdio.h>
#endif
#include "DpuClean.h"
#include "DpuSmmu.h"
#include "DpuDpDma.h"
#include "DpuCadence.h"
#include "DpuCursorPlan.h"
#include "DpuFlipRing.h"
#include "DpuLatchSchedule.h"
#include "DpuModes.h"
#include "DpuOverlayPlan.h"
#include "DpuScaler.h"
#include "PianoDpuFlipClient.h"

namespace pianodpu {
namespace flip {

// ------------------------------------------------------------------------------------------------------------------ facts
// TOP0 interrupts (msm dpu_hw_interrupts: INTR_EN +0x10, INTR_STATUS +0x14, INTR_CLEAR +0x18; the status latches whether or not the
// bit is enabled, msm clears every set bit and masks by the enable afterwards): INTF1 vsync 27, underruns INTF1 26 / INTF2 28.
constexpr uint32_t kTopIntrClear = 0x018;
constexpr uint32_t kVsyncIntf1 = 1u << 27, kUnderrunBits = 1u << 26 | 1u << 28;
// MDSS HW_INTR_STATUS bit 0: the DPU (its hwirq 0); the MDSS line is GIC SPI 83, level high (DT display-subsystem@ae00000).
constexpr uint32_t kMdssIntrMdp = 1u << 0;
constexpr uint32_t kSpiMdss = 83;
constexpr uint32_t kFormatAlphaEnable = 1u << 8;   // SRC_FORMAT SRCC3_EN: per-pixel alpha
constexpr uint32_t kFourccBgra = 0x42475241u;      // 'BGRA'
constexpr uint32_t kShiftRows = 64;                // level 2: the boot framebuffer shown 64 rows lower
constexpr uint32_t kRowAlign = 64;                 // rows and offsets: multiples of 64 bytes (the policy: see checkSurface)

// The SPI handler: what the MDSS line carries now. Clears the DPU's enabled status bits (the line drops) and returns them; 0 is a
// stray (the caller's storm guard counts it).
template <class Rd, class Wr>
uint32_t serviceIrq(Rd rd, Wr wr)
{
  if (!(rd(kMdss + kMdssIntrStatus) & kMdssIntrMdp)) return 0;
  const uint32_t mine = rd(kMdp + kTopIntrStatus) & rd(kMdp + kTopIntrEn);
  if (mine) wr(kMdp + kTopIntrClear, mine);
  return mine;
}

// --------------------------------------------------------------------------------------------------------------- the path
// One pipe of the boot framebuffer's path, as found (what the revert writes back) and where each of its rects starts in it.
struct PipeState {
  unsigned pipe = 0;          // kPipes index
  bool multirect = false;     // rect 1 fetches too (SRC1, YSTRIDE0's upper half, SRC_FORMAT_REC1)
  uint32_t addr[2] = {0, 0}, offset[2] = {0, 0}, ystride0 = 0, format[2] = {0, 0};
  uint32_t unpack = 0, opMode = 0;
};
struct FlipPath {
  bool ok = false;
  const char *why = nullptr;
  int ctl = -1;
  uint32_t flushMask = 0;
  unsigned count = 0;         // pipes
  PipeState pipe[4];
  unsigned rects = 0;
  bool alpha = false;         // a rect's format uses per-pixel alpha: cleared while a surface is shown
  bool counter = false;       // INTF1's frame counter runs
  uint64_t flushPa() const { return kMdp + kCtlBase + kCtlStride * unsigned(ctl) + kCtlFlush; }
};
inline FlipPath flipPath(const Survey &s, uint32_t flushOverride)
{
  FlipPath f;
  if (!s.clocks.readable) {
    f.why = "the display clocks' gate is closed: nothing was surveyed";
    return f;
  }
  const Path p = viewPath(s);
  f.ctl = p.ctl;
  f.alpha = p.alpha;
  f.counter = viewIntf(s.intfs[1]).frameCounter;
  if (p.ctl < 0) f.why = "no CTL drives INTF1/INTF2";
  else if (!p.view.video) f.why = "the CTL is in command mode (a flip there needs START)";
  else if (!p.splashRects) f.why = "no pipe fetches the boot framebuffer";
  else if (!p.flippable) f.why = "the boot framebuffer's pipes need more than an address change ('BGRA' linear, stride 12800)";
  else if (!p.stagedOk) f.why = "a pipe of the boot framebuffer is not staged in the CTL's mixers";
  if (f.why) return f;
  for (unsigned i = 0; i < kPipeCount; ++i) {
    if (!((p.splashPipes >> i) & 1u)) continue;
    const PipeRegs &r = s.pipes[i];
    const PipeView v = viewPipe(r);
    if (v.rect1 && !(v.fromSplash[0] && v.fromSplash[1])) {
      f.why = "a multirect pipe with one rect outside the boot framebuffer";
      return f;
    }
    if (f.count == 4) {
      f.why = "more than four pipes fetch the boot framebuffer";
      return f;
    }
    PipeState &ps = f.pipe[f.count++];
    ps.pipe = i;
    ps.multirect = v.rect1;
    ps.ystride0 = r.ystride[0];
    ps.format[0] = r.format;
    ps.format[1] = r.format1;
    ps.unpack = r.unpack;
    ps.opMode = r.opMode;
    for (unsigned k = 0; k < (v.rect1 ? 2u : 1u); ++k) {
      ps.addr[k] = v.addr[k];
      ps.offset[k] = v.addr[k] - uint32_t(kSplash);
      ++f.rects;
    }
  }
  f.flushMask = flushOverride ? flushOverride : flipFlushMask(p.splashPipes);
  f.ok = true;
  return f;
}

// Where the pipes fetch: the address of the boot framebuffer's pixel (0, 0) in the buffer shown, and its row bytes. A rect that starts
// at offset o in the boot framebuffer (row o / 12800, byte o % 12800) starts at the same row and byte of that buffer.
struct Target {
  uint32_t base = uint32_t(kSplash), stride = kSplashStride;
  bool surface = false;       // not the boot framebuffer (the alpha bit cleared when the path has one)
  overlay::BaseSize scale{};
};
constexpr uint32_t rectAddress(uint32_t offset, const Target &t)
{
  return t.base + (offset / kSplashStride) * t.stride + offset % kSplashStride;
}
inline bool sameTarget(const Target &a, const Target &b)
{
  return a.base == b.base && a.stride == b.stride && a.surface == b.surface && a.scale == b.scale;
}

// The surface rules (the 'BGRA' requests NativeGopDisplay sends). Rows and offsets in multiples of 64 bytes is this driver's policy,
// not a measured DPU limit: the boot framebuffer's 12800 and msm's buffers on this DPU (32-pixel aligned pitch, 128 bytes) satisfy
// it, an odd surface is copied instead. Only plain 'BGRA' is taken: an '&BGA' frame (27.3's WindowServer framebuffers) arrives here
// already normalized by its producer (NativeGopDisplay, native-gop-display-flip-lossless=1: plane 0's offset and rows as 'BGRA'),
// since this driver has no plane accessors to repair a top-level layout itself.
struct Need {
  uint32_t result = kPianoDpuFlipShown;
  uint64_t bytes = 0;         // from the offset: the last row's end
};
inline Need checkSurface(const PianoDpuFlipRequest &r, uint32_t version = kPianoDpuFlipVersion)
{
  Need n;
  if (r.size < sizeof(PianoDpuFlipRequest) || r.version != version) n.result = kPianoDpuFlipVersionMismatch;
  else if (r.format != kFourccBgra) n.result = kPianoDpuFlipFormat;
  else if (r.planes > 1) n.result = kPianoDpuFlipPlanes;
  else if (r.width < kPanelWidth || r.height < kPanelHeight) n.result = kPianoDpuFlipSize;
  else if (r.rowBytes > 0xffff || r.rowBytes < uint64_t(kPanelWidth) * 4 || r.rowBytes % kRowAlign) n.result = kPianoDpuFlipStride;
  else if (r.offset % kRowAlign) n.result = kPianoDpuFlipAlign;
  if (n.result != kPianoDpuFlipShown) return n;
  n.bytes = (uint64_t(kPanelHeight) - 1) * r.rowBytes + uint64_t(kPanelWidth) * 4;
  if (r.offset > smmu::kSlotBytes || r.offset + n.bytes + 4096 > smmu::kSlotBytes - smmu::kGuardPages * 4096ull)
    n.result = kPianoDpuFlipSize;
  return n;
}

// The boot loader's translation of the splash, walked every 2 MiB and at its last page (a bank with translation on is taken over
// only when it maps the boot framebuffer to itself: the switch through "off" then changes nothing on the panel).
template <class Load64>
bool splashIdentity(const SmmuBank &b, Load64 load64, unsigned *walks, uint64_t *badIova)
{
  *walks = 0;
  for (uint64_t at = kSplash;; at += 0x200000) {
    const uint64_t iova = at < kSplash + kSplashBytes ? at : kSplash + kSplashBytes - 0x1000;
    const Walk w = walk(b, iova, load64);
    ++*walks;
    if (!w.ok || w.pa != iova) {
      *badIova = iova;
      return false;
    }
    if (at >= kSplash + kSplashBytes) return true;
  }
}

// --------------------------------------------------------------------------------------------------------------- the engine
struct Config {
  uint32_t level = 1;         // piano-dpu-flip: 1 reflush, 2 shift, 3 SMMU pattern, 4 serve flips, 5 cursor probe then serve
  bool irq = true;            // piano-dpu-irq: the vsync interrupt (else CTL_FLUSH polled every ~1 ms)
  uint32_t clean = 1;         // piano-dpu-clean: 0 never, 1 through a cacheable alias when one can be made, 2 required
  bool cleanSkip = false;     // piano-dpu-clean-skip=1: strict cleans, WC-preserving aperture
  bool directScanout = false;
  bool scaler = false;
  bool forceFullClean = false;  // same-boot control for the conditional policy
  uint32_t flush = 0;         // piano-dpu-flush: a CTL_FLUSH mask instead of the pipes' bits (0)
  bool underrun = true;       // piano-dpu-underrun: an underrun reverts
  uint32_t latchMs = 50;      // piano-dpu-latch: the latch timeout
  uint32_t watchS = 10;       // piano-dpu-watch: the fault/underrun check while a surface is shown (0 off)
  uint32_t reflushes = 3;     // level 1
  uint32_t holdMs = 2000;     // levels 2 and 3: how long the shifted picture / the pattern stays
  uint32_t minuteMs = 60000;  // level 3: the second fault check
  uint32_t summaryS = 60;     // the rate-limited summary line
  uint32_t detailFlips = 8;   // flips logged one by one
  uint32_t cadenceS = 0;      // piano-dpu-cadence=S (default 0 off): a "cadence N:" line every S s of flips (DpuCadence.h)
  uint32_t cleanThreads = 1;  // piano-dpu-clean-threads=N (1..8, default 1): the clean of a flip split over N threads (DpuFlip.cpp)
  bool latch2Stage = false;   // piano-dpu-latch-2stage=1: adaptive polling when the vsync IRQ is unavailable
  // The DP scanout's pipe query (dp::dpScanoutHoldsPipe, DpuDpKernel.h; null on the host model): the cursor plane refuses a pipe
  // a DP lease routes. The DP lease in turn never chooses the cursor plane's pipe while that plane is enabled (DpuDpKernel.cpp).
  bool (*dpHoldsPipe)(unsigned) = nullptr;
};

enum class State : uint8_t { off, ready, failed };

struct Latch {
  bool ok = false;
  uint32_t us = 0, irqs = 0, slices = 0, flush = 0;
};

// piano-dpu-cadence: what a period of flips showed (the 120 Hz analysis, private notes GPU-120.md: the interval between two latched
// flips of new surfaces is the presented cadence; the CPU part before the flush decides whether one period of 8.333 ms is enough).
struct Cadence {
  Hist interval, clean, latch, work, arrive;
  uint64_t lastLatchUs = 0, windowStartUs = 0, flips = 0, reshows = 0, gaps = 0, lines = 0;
  static constexpr uint64_t kGapUs = 100000;   // a longer interval is idle, not a cadence: counted, not in the histogram
  void reset(uint64_t now)
  {
    interval.clear();
    clean.clear();
    latch.clear();
    work.clear();
    arrive.clear();
    windowStartUs = now;
    flips = reshows = gaps = 0;
  }
};

struct Stats {
  uint64_t flips = 0, reshows = 0, toBoot = 0, maps = 0, evictions = 0, cleans = 0, uncleaned = 0;
  uint64_t latchUs = 0, latchMaxUs = 0, mapUs = 0, cleanUs = 0, workUs = 0, copyUs = 0;
  uint64_t refused[kPianoDpuFlipResults] = {};
  uint64_t windowStartUs = 0, windowFlips = 0, windowRefused = 0;
  uint64_t cleanSkips = 0, cleanInits = 0, cleanFailures = 0, aliasFailures = 0, cleanCheckUs = 0;
  uint64_t cleanFull = 0, cleanPolicyWrites = 0, cleanUnderruns = 0;
  uint64_t cleanReasons[unsigned(CleanReason::count)] = {};

  void recordCleanShown(CleanEpoch::Action action)
  {
    if (action == CleanEpoch::Action::skipped) ++cleanSkips;
    else if (action == CleanEpoch::Action::initialized) ++cleanInits;
    else if (action == CleanEpoch::Action::fallback) ++cleanFull;
  }

  template<class Line>
  void formatClean(Line line) const
  {
    const auto n = [](uint64_t value) { return static_cast<unsigned long long>(value); };
    line("clean: shown %llu maps %llu evictions %llu passes %llu init %llu skip %llu failed %llu alias-failed %llu without %llu",
         n(flips + reshows), n(maps), n(evictions), n(cleans), n(cleanInits), n(cleanSkips), n(cleanFailures), n(aliasFailures), n(uncleaned));
    const auto reason = [&](CleanReason r) { return n(cleanReasons[unsigned(r)]); };
    line("clean: fallback forced %llu handoff %llu unknown-mode %llu mode %llu attrs %llu backing %llu init-clean %llu",
         reason(CleanReason::forced), reason(CleanReason::handoff), reason(CleanReason::unknownMode), reason(CleanReason::mode),
         reason(CleanReason::attributes), reason(CleanReason::backing), reason(CleanReason::initialClean));
    line("clean: pixel-us %llu check-us %llu", n(cleanUs), n(cleanCheckUs));
  }
};

struct CleanQualification {
  int policy = -1;   // -1 legacy, 0 strict full clean, 1 verified-WC skip
  bool serving = false;
  uint32_t pendingUnderruns = 0;   // acknowledged by the IRQ, not yet consumed by the flip/watch path
};

struct CursorSnapshot {
  bool haveBank = false, haveMixers = false;
  unsigned bank = 0;
  uint32_t sctlr = 0, ttbrLo = 0, ttbrHi = 0, fsr = 0;
  uint32_t pipeActive = 0, fetchActive = 0;
  overlay::BlendStage base[2], cursor[2];
};

template <class Hw>
class Flipper {
  bool presentationQuarantined = false;
  bool nativeCopyPending = false;
  uint64_t latchAnchorUs = 0;
  uint32_t latchAnchorClocks = 0;
  uint64_t latchCoarseSleeps = 0, latchFineSleeps = 0, latchCoarseOvershoots = 0;
  bool cursorDisplayOn = true, cursorStaged = false;
  overlay::CursorTarget cursorShown;
  overlay::Plan cursorBase;
  smmu::Slot cursorSlots[smmu::kCursorSlots];
  struct MixerBlank {
    uint64_t source, border;
    uint32_t selector, color0, color1;
  } savedMixer[2] = {};

 public:
  constexpr explicit Flipper(Hw &h) : hw(h) {}   // constant-initialized as a kernel global: no static constructor

  Hw &hw;
  Config cfg;
  uint32_t framePeriodUs = 0;   // the running frame period when the idle refresh lowered the rate, else 0 (latchLimitUs)
  uint32_t measuredFramePeriodUs = 0;  // slower of the bonded links at the boot survey
  FlipPath path;
  State state = State::off;
  bool smmuOn = false;
  bool sharedContext = false; // the DP leaf tables are permanently linked
  smmu::BankPlan plan;
  smmu::BankRegs found;
  smmu::Tables tables;
  smmu::Slots slots;
  uint64_t guardPa = 0;
  Target current;             // what the pipes fetch (latched)
  uint32_t intrEn = 0;        // TOP INTR_EN as this driver keeps it
  uint32_t baseEn = 0;        // bits enabled whenever we run (the underruns, when their status does not latch by itself)
  bool rawLatch = true;       // TOP INTR_STATUS latches the vsync with its enable off
  uint32_t foundIntrEn = 0;
  uint32_t mdssBefore = 0;    // MDSS HW_INTR_STATUS after the DPU's enables went off: another block holds the line when not 0
  const char *failure = nullptr;
  Stats st;
  Cadence cad;
  flipring::Ring ring;        // piano-dpu-flip-ring=1: one record per latched new surface (DpuFlipRing.h); off without slots
  CleanEpoch cleanEpochs[smmu::kSlots];
  uint64_t backingBytes[smmu::kSlots] = {};
  bool directShown = false, directUncertain = false, directFailed = false;
  bool directShadowLatched = false;  // retry TLB cleanup without staging another shadow flush
  bool directCounterVerified = false;
  uint32_t directFlush = 0;
  unsigned directStage = 0;
  scaler::Registers inheritedScaler[2];
  bool scalerSaved = false, scalerStaged = false, scalerRefusalLogged = false;
  uint64_t *pages = nullptr;   // kSlotPages entries, the caller's (64 KiB: not in the kext's __DATA, which the KC has little room for)

  bool quarantined() const { return __atomic_load_n(&presentationQuarantined, __ATOMIC_ACQUIRE); }
  bool needsNativeCopy() const { return __atomic_load_n(&nativeCopyPending, __ATOMIC_ACQUIRE); }
  // The caller owns the transaction lock. Keep current/pending windows and
  // their pins in place until an external recovery can prove quiescence.
  void quarantine() { __atomic_store_n(&presentationQuarantined, true, __ATOMIC_RELEASE); }

  void invalidateCleanEpochs()
  {
    for (auto &epoch : cleanEpochs) epoch = {};
  }

  void invalidateLatchAnchor()
  {
    if (cfg.latch2Stage) latchAnchorUs = 0;
  }

  // --------------------------------------------------------------------------------------------- the interrupt enables
  void writeEn(uint32_t v)
  {
    intrEn = v;
    hw.wr(kMdp + kTopIntrEn, v);
    hw.barrier();
  }
  void vsyncOn()
  {
    hw.vsyncArm();   // first: an interrupt right after the enable already counts
    hw.wr(kMdp + kTopIntrClear, kVsyncIntf1);
    writeEn(intrEn | kVsyncIntf1);
  }
  void vsyncOff()
  {
    // A vsync client (NativeGopDisplay's ticks, PianoDpuVblankFunction) owns its bit while armed: the flip's
    // enable-off does not take it (the handler triggers its source per edge, K11 #6).
    writeEn((intrEn & ~kVsyncIntf1) | (hw.clientVsync() & kVsyncIntf1));
    hw.wr(kMdp + kTopIntrClear, kVsyncIntf1);
    hw.barrier();
  }
  // Underrun bits since the last call (the raw status, and what the handler cleared), cleared.
  uint32_t underruns()
  {
    const uint32_t bits = (hw.rd(kMdp + kTopIntrStatus) | hw.takeIrqBits()) & kUnderrunBits;
    if (bits) {
      if (cfg.cleanSkip) ++st.cleanUnderruns;
      hw.wr(kMdp + kTopIntrClear, bits);
    }
    return bits;
  }
  uint32_t fsr()
  {
    if (!smmuOn) return 0;
    const uint32_t status = hw.smmuRd(plan.cb + smmu::kFsr);
    if (sharedContext && (status & smmu::kFsrFaults) && !(status & (1u << 31)) &&
        hw.smmuRd(plan.cb + smmu::kFarHi) == 0 && dp::externalIova(hw.smmuRd(plan.cb + smmu::kFarLo)))
      return 0; // the DP worker sees the raw fault and withdraws its generation
    return status;
  }
  uint32_t intf(unsigned link, uint32_t reg)
  {
    return hw.rd(kMdp + kIntfBase + link * kIntfStride + reg);
  }
  uint32_t frames() { return intf(1, kIntfFrameCount); }

  bool bondedDirect()
  {
    const uint64_t ctl = kMdp + kCtlBase + unsigned(path.ctl) * kCtlStride;
    if (hw.rd(ctl + kCtlIntfActive) != 6 || hw.rd(ctl + kCtlIntfMaster) != 2) return false;
    const unsigned h = intf(1, kIntfHsyncCtl) >> 16;
    const unsigned period = intf(1, kIntfVsyncPeriod);
    if (!h || h != intf(2, kIntfHsyncCtl) >> 16 || period != intf(2, kIntfVsyncPeriod) ||
        period % h || !(intf(1, kIntfEn) & intf(2, kIntfEn) & 1u)) return false;
    const unsigned total = period / h;
    const unsigned a = intf(1, kIntfLineCount), b = intf(2, kIntfLineCount);
    const unsigned phase = a >= b ? a - b : b - a;
    return total > kPanelHeight && a < total && b < total && (phase <= 12 || total - phase <= 12);
  }

  // ------------------------------------------------------------------------------------------------- program and latch
  void programFrame(const Target &t)
  {
    if (t.scale.scaled() || scalerStaged) {
      for (unsigned side = 0; side < 2; ++side) {
        const auto words = t.scale.scaled() ? scaler::rgb(overlay::baseRect(side, t.scale), path.pipe[side].opMode)
                                            : inheritedScaler[side];
        scaler::write(hw, side, words);
      }
      scalerStaged = true;
    }
    for (unsigned i = 0; i < path.count; ++i) {
      const PipeState &ps = path.pipe[i];
      const uint64_t b = kMdp + kPipes[ps.pipe].base;
      hw.wr(b + kSrc0Addr, rectAddress(ps.offset[0], t));
      if (ps.multirect) hw.wr(b + kSrc1Addr, rectAddress(ps.offset[1], t));
      hw.wr(b + kYStride0, ps.multirect ? t.stride << 16 | t.stride : (ps.ystride0 & 0xffff0000u) | t.stride);
      const uint32_t clear = t.surface && path.alpha ? kFormatAlphaEnable : 0;
      hw.wr(b + kSrcFormat, ps.format[0] & ~clear);
      if (ps.multirect) hw.wr(b + kSrcFormatRec1, ps.format[1] & ~clear);
    }
  }
  void waitLatchSlice(Latch &l, uint64_t remaining)
  {
    const bool live = hw.irqLive();
    const uint64_t before = hw.nowUs();
    ++l.slices;
    if (hw.waitVsync(uint32_t(remaining < 10000 ? remaining : 10000))) {
      ++l.irqs;
      hw.irqDelivered();
    } else if (live && hw.nowUs() - before >= 10000) {
      hw.irqMiss();
    }
  }

  struct LatchPoll {
    uint32_t clocks = 0, periodUs = 0, frame = 0;
    uint64_t beforeUs = 0;
    bool coarse = false;
  };

  LatchPoll latchPoll()
  {
    if (!cfg.latch2Stage || state != State::ready || hw.irqLive()) return {};
    // On piano the live INTF1 period is in clocks at the fixed DPU timing
    // rate (DpuHw.h and DpuModes.h). It also covers fixed and VFP mode changes
    // when the boot survey or the idle timeout's framePeriodUs is out of date.
    const uint32_t clocks = intf(1, kIntfVsyncPeriod);
    const uint64_t periodUs = (uint64_t(clocks) * 1000000 + modes::kPixelClockHz / 2) / modes::kPixelClockHz;
    if (periodUs < 1000000 / modes::kHighModeHz || periodUs > 1000000 / modes::kFamilyMinHz ||
        !(intf(1, kIntfEn) & 1) || (intf(1, kIntfCountEn) & 3) != 3)
      return {};
    return {clocks, uint32_t(periodUs)};
  }

  void waitLatchPoll(Latch &l, LatchPoll &poll, uint64_t now, uint64_t remaining)
  {
    const uint32_t coarse = !l.slices && poll.clocks == latchAnchorClocks
                                ? coarseLatchDelayUs(poll.periodUs, latchAnchorUs, now) : 0;
    // If the original latch deadline comes first, poll finely up to it.
    poll.coarse = coarse && coarse < remaining;
    const uint32_t delay = poll.coarse ? coarse : kLatchPollUs;
    poll.beforeUs = now;
    poll.frame = frames();
    ++l.slices;
    if (poll.coarse) ++latchCoarseSleeps;
    else ++latchFineSleeps;
    hw.sleepLatchPollUs(delay < remaining ? delay : uint32_t(remaining));
  }

  void finishLatchPoll(const LatchPoll &poll, uint64_t now, bool late)
  {
    if (late || poll.coarse) {
      invalidateLatchAnchor();
      if (!late) ++latchCoarseOvershoots;
    } else if (now - poll.beforeUs <= kLatchLeadUs && uint32_t(frames() - poll.frame) == 1) {
      // CTL accepted the flip and INTF1 advanced during a short fine wait.
      // A delayed wake or a clear within the same frame cannot train phase.
      latchAnchorUs = now;
      latchAnchorClocks = poll.clocks;
    }
  }

  // The latch timeout: piano-dpu-latch, or two frames of the running rate when the idle refresh (DpuIdle.h) stretched the frame
  // past it (a 20 Hz frame is 50 ms, the default timeout). framePeriodUs is written under the transaction lock, by the slices.
  uint64_t latchLimitUs() const
  {
    const uint64_t configured = uint64_t(cfg.latchMs) * 1000, frames = 2ull * framePeriodUs + 2000;
    return framePeriodUs && frames > configured ? frames : configured;
  }
  Latch waitLatch(uint32_t flush)
  {
    Latch l;
    const uint64_t t0 = hw.nowUs(), limit = latchLimitUs();
    LatchPoll poll = latchPoll();
    for (;;) {
      l.flush = hw.rd(path.flushPa());
      const uint64_t dt = hw.nowUs() - t0;
      l.us = uint32_t(dt);
      if (!(l.flush & flush)) {
        if (poll.clocks && l.slices) finishLatchPoll(poll, t0 + dt, dt >= limit);
        l.ok = true;
        return l;
      }
      if (dt >= limit) {
        if (poll.clocks) invalidateLatchAnchor();
        return l;
      }
      if (poll.clocks) waitLatchPoll(l, poll, t0 + dt, limit - dt);
      else waitLatchSlice(l, limit - dt);
    }
  }
  uint64_t scalerLatchLimitUs() const
  {
    // Acceptance can take one frame and the bonded drain can take another.
    constexpr uint32_t inheritedUs = (1000000u + modes::kInheritedModeHz - 1) / modes::kInheritedModeHz;
    const uint32_t measured = measuredFramePeriodUs > inheritedUs ? measuredFramePeriodUs : inheritedUs;
    const uint64_t frames = 2ull * (framePeriodUs > measured ? framePeriodUs + 1 : measured) + 2000;
    const uint64_t configured = latchLimitUs();
    return frames > configured ? frames : configured;
  }
  Latch waitDirectLatch(uint64_t limit)
  {
    Latch l;
    const uint64_t start = hw.nowUs();
    LatchPoll poll = latchPoll();
    bool accepted = false;
    uint32_t left = 0, right = 0;
    for (;;) {
      l.flush = hw.rd(path.flushPa());
      const uint64_t now = hw.nowUs();
      l.us = uint32_t(now - start);
      if (!l.flush) {
        const uint32_t a = frames(), b = intf(2, kIntfFrameCount);
        if (accepted) {
          // The baseline is taken only after observing CTL acceptance.
          // A later edge on both links gives the outgoing frame time to drain.
          const uint32_t da = a - left, db = b - right;
          if (da && da == db && bondedDirect()) {
            l.ok = true;
            return l;
          }
        } else {
          if (poll.clocks && l.slices) finishLatchPoll(poll, now, now - start >= limit);
          left = a;
          right = b;
          accepted = true;
        }
      }
      if (l.us >= limit) {
        if (poll.clocks) invalidateLatchAnchor();
        return l;
      }
      // After CTL acceptance the existing bonded drain still requires an
      // additional edge on both links before the outgoing backing can retire.
      if (poll.clocks && !accepted) waitLatchPoll(l, poll, now, limit - l.us);
      else waitLatchSlice(l, limit - l.us);
    }
  }

  // One flush to t with the vsync interrupt on for it. current follows only a latch.
  Latch flushTo(const Target &t, uint32_t flush = 0, const overlay::CursorTarget *cursor = nullptr,
                PianoDpuCursorResult *cursorResult = nullptr)
  {
    const bool requireFrame = flush != 0;  // the direct lease retires only at a frame boundary
    if (!flush) flush = path.flushMask;
    Latch l = present(&t, flush, requireFrame, cursor, cursorResult);
    if (l.ok && scalerStaged && !t.scale.scaled()) {
      for (unsigned side = 0; side < 2; ++side)
        l.ok &= scaler::read(hw, side) == inheritedScaler[side];
    }
    if (l.ok) {
      if (scalerStaged && !t.scale.scaled())
        hw.note("RGB scaler restored inherited VIG geometry and registers");
      current = t;
      scalerStaged = t.scale.scaled();
    }
    return l;
  }

  Latch present(const Target *frame, uint32_t flush, bool requireFrame, const overlay::CursorTarget *cursor,
                PianoDpuCursorResult *result)
  {
    using Result = PianoDpuCursorResult;
    const uint32_t cursorMask = cursor ? (cursorStaged ? overlay::kCursorStageFlush : overlay::cursorFlush(cursorShown, *cursor)) : 0;
    if (!flush && !cursorMask) return {.ok = true};
    const bool retire = cursorMask && (cursorStaged || (cursorShown.visible() && cursorShown.slot != cursor->slot));
    const uint64_t ctl = path.flushPa() - kCtlFlush;
    if (cursorMask) {
      // A failed readback can leave partially staged shadow registers.
      // Remember the write before touching either mixer.
      cursorStaged = true;
      if (cursor->visible() && !overlay::cursorPipe(hw, cursorShown, *cursor)) {
        if (result) *result = Result::readback;
        return {};
      }
      if (cursorMask == overlay::kCursorStageFlush) overlay::cursorStage(hw, ctl, cursor->visible());
      hw.barrier();
      if (cursor->visible() && !overlay::cursorStageReads(hw, ctl, true)) {
        if (result) *result = Result::readback;
        return {};
      }
    }
    vsyncOn();
    if (frame) programFrame(*frame);
    hw.barrier();
    hw.wr(path.flushPa(), flush | cursorMask);
    hw.barrier();
    // A second edge drains a replaced glyph before its IOVA can be recycled.
    Latch l = requireFrame || retire ? waitDirectLatch(scalerStaged ? scalerLatchLimitUs() : latchLimitUs())
                                    : waitLatch(flush | cursorMask);
    vsyncOff();
    if (cursorMask) {
      if (l.ok && !overlay::cursorStageReads(hw, ctl, cursor->visible())) {
        l.ok = false;
        if (result) *result = Result::readback;
      }
      if (l.ok) {
        cursorShown = *cursor;
        cursorStaged = false;
      } else if (result && *result == Result::shown) {
        *result = Result::latch;
      }
    }
    return l;
  }

  // ------------------------------------------------------------------------------------------------------------ setup
  // The path from the survey, the DPU's interrupt enables off (this driver's from now on), their status cleared, then 20 ms:
  // whether the vsync status latches with its enable off (the latch wait and the underrun check rely on it), the underrun
  // baseline, the frame counter. True when the path can be flipped.
  bool setup(const Survey &s)
  {
    path = flipPath(s, cfg.flush);
    if (!path.ok) {
      hw.note("B1b: not flippable: %s", path.why);
      return false;
    }
    if (path.ctl == 0 && path.count == 2 && !cfg.flush) {
      cursorBase = overlay::makePlan({true, overlay::kCursorStage});
      // Preserve the firmware's opaque boot-plane blend words. The direct
      // scanout model's generated blend words are for a different handoff.
      for (unsigned side = 0; side < 2; ++side) {
        auto &stage = cursorBase.lm[side].fg[overlay::kCursorStage - 1];
        stage.op = s.lms[side].op[overlay::kCursorStage - 1];
        stage.constAlpha = s.lms[side].alpha[overlay::kCursorStage - 1];
      }
    }
    foundIntrEn = hw.rd(kMdp + kTopIntrEn);
    writeEn(0);
    hw.wr(kMdp + kTopIntrClear, 0xffffffffu);
    hw.barrier();
    mdssBefore = hw.rd(kMdss + kMdssIntrStatus);
    const uint32_t f0 = frames();
    hw.sleepMs(20);
    const uint32_t status = hw.rd(kMdp + kTopIntrStatus), f1 = frames();
    directCounterVerified = f1 != f0;
    rawLatch = (status & kVsyncIntf1) != 0;
    hw.wr(kMdp + kTopIntrClear, status);
    baseEn = rawLatch ? 0 : kUnderrunBits;
    if (baseEn) writeEn(baseEn);
    char list[64];
    size_t n = 0;
    list[0] = 0;
    for (unsigned i = 0; i < path.count && n < sizeof list; ++i)
      n += size_t(snprintf(list + n, sizeof list - n, "%s%s%s", i ? "+" : "", kPipes[path.pipe[i].pipe].name,
                           path.pipe[i].multirect ? " (2 rects)" : ""));
    hw.note("B1b: path %s, ctl%d flush %08x%s, alpha %s; dpu intr en was %08x (now %08x), status in 20 ms %08x (vsync %s with its "
            "enable off, underrun %s), mdss status %08x%s; intf1 frames %u -> %u%s",
            list, path.ctl, path.flushMask, cfg.flush ? " (piano-dpu-flush)" : "", path.alpha ? "on: cleared while a surface is shown" : "off",
            foundIntrEn, intrEn, status, rawLatch ? "latches" : "does NOT latch (underruns enabled to latch)",
            (status & kUnderrunBits) ? "SET" : "clear", mdssBefore, mdssBefore ? " (another block holds the line: no interrupt)" : "",
            f0, f1, path.counter ? "" : " (counter off)");
    if (cfg.underrun && (status & kUnderrunBits)) {
      hw.note("B1b: an underrun before any flip: the check would mean nothing (piano-dpu-underrun=0 ignores underruns); stopped");
      return false;
    }
    return true;
  }
  bool interruptWanted() const { return cfg.irq && !mdssBefore; }

  // ------------------------------------------------------------------------------------------------- the ladder steps
  // Step 1: the boot framebuffer's own addresses written again and flushed: latched, the frame counter moving, no underrun.
  bool reflush(unsigned n, unsigned of)
  {
    const uint32_t f0 = frames();
    const Latch l = flushTo(Target{});
    const uint32_t f1 = frames(), u = underruns();
    const bool pass = l.ok && (!path.counter || f1 != f0) && !(cfg.underrun && u);
    hw.note("flip 1: reflush %u/%u: ctl%d flush %08x %s in %u us (%u vsync interrupts, %u waits), frames %u -> %u, underrun %s: %s", n,
            of, path.ctl, path.flushMask, l.ok ? "latched" : "did NOT latch", l.us, l.irqs, l.slices, f0, f1, u ? "SET" : "none",
            pass ? "pass" : "FAIL");
    if (!pass) fail(!l.ok ? "the reflush did not latch" : u ? "an underrun at the reflush" : "the frame counter stopped");
    return pass;
  }
  // Step 2: the boot framebuffer 64 rows lower for holdMs (a visible jolt, no SMMU), then back.
  bool shift()
  {
    const Target down{uint32_t(kSplash) + kShiftRows * kSplashStride, kSplashStride, false};
    const Latch a = flushTo(down);
    hw.note("flip 2: the boot framebuffer + %u rows (address %08x): %s in %u us; held %u ms", kShiftRows, rectAddress(path.pipe[0].offset[0], down),
            a.ok ? "latched" : "did NOT latch", a.us, cfg.holdMs);
    if (!a.ok) {
      revert("the shifted flip did not latch");
      return false;
    }
    hw.sleepMs(cfg.holdMs);
    const uint32_t u = underruns();
    const Latch b = flushTo(Target{});
    hw.note("flip 2: back to the boot framebuffer: %s in %u us; underrun %s: %s", b.ok ? "latched" : "did NOT latch", b.us, u ? "SET" : "none",
            b.ok && !(cfg.underrun && u) ? "pass" : "FAIL");
    if (!b.ok) {
      revert("the flip back did not latch");
      return false;
    }
    if (cfg.underrun && u) {
      fail("an underrun while shifted");
      return false;
    }
    return true;
  }

  // Step 3 (and 4): the bank in place. smmuLevel: piano-dpu-smmu; identityVerified: the boot loader's tables (when translation is on)
  // map the boot framebuffer to itself.
  using ReserveExternal = bool (*)(const smmu::Tables &);
  bool smmuStart(const SmmuSurvey &m, bool identityVerified, ReserveExternal reserveExternal = nullptr)
  {
    SmmuIo io{hw};
    const uint32_t idr0 = io.rd(smmu::kIdr0), idr2 = io.rd(smmu::kIdr2);
    plan = smmu::planBank(m, idr0, idr2, identityVerified);
    if (!plan.ok) {
      hw.note("smmu: not taken: %s (route %s)", plan.why, routeName(plan.route));
      return false;
    }
    tables.stage = plan.stage;
    if (!hw.allocTables(&tables.cpu, &tables.pa) || !hw.allocGuard(&guardPa)) {
      hw.note("smmu: no memory for the tables (%u pages, physically contiguous) or the guard page", smmu::kTablePages);
      return false;
    }
    smmu::buildTables(tables, [&](const void *p, size_t n) { hw.clean(p, n); });
    const Walk splash = smmu::lookup(tables, uint32_t(kSplash)), end = smmu::lookup(tables, uint32_t(kSplash + kSplashBytes - 4));
    const Walk window = smmu::lookup(tables, smmu::kWindowBase), low = smmu::lookup(tables, 0x1000);
    if (!splash.ok || splash.pa != kSplash || !end.ok || end.pa != kSplash + kSplashBytes - 4 || window.ok || low.ok) {
      hw.note("smmu: our own table does not translate as built: not taken");
      return false;
    }
    found = smmu::readBank(io, plan.cb);
    if ((found.sctlr & smmu::kSctlrM) != (route(m) == Route::bankOn ? smmu::kSctlrM : 0u)) {
      hw.note("smmu: bank %u's SCTLR changed since the survey (now %08x): not taken", plan.bank, found.sctlr);
      return false;
    }
    const bool externalReserved = reserveExternal && reserveExternal(tables);
    hw.note("smmu: bank %u (group %u, %s, cbar %08x cba2r %08x) as found: sctlr %08x tcr %08x tcr2 %08x ttbr0 %08x%08x mair0 %08x; idr0 %08x "
            "idr2 %08x (output %u bits); our table at %#llx (%u pages): identity 0x80000000-0xffffffff, windows %#x + %u x 32 MiB",
            plan.bank, plan.group, plan.stage == smmu::Stage::s1 ? "stage 1" : "stage 2", plan.cbar, plan.cba2r, found.sctlr, found.tcr,
            found.tcr2, found.ttbr0hi, found.ttbr0lo, found.mair0, idr0, idr2, smmu::kPaBits[plan.pasize], (unsigned long long)tables.pa,
            smmu::kTablePages, smmu::kWindowBase, smmu::kSlots);
    const smmu::EnableResult r = smmu::enableBank(plan, found, tables.pa, 50000, io);
    const smmu::BankRegs now = smmu::readBank(io, plan.cb);
    if (!r.ok) {
      hw.note("smmu: translation NOT on: %s; fsr %08x far %08x%08x fsynr0 %08x after %u us; bank %s (sctlr %08x ttbr0 %08x%08x)", r.why, r.fsr,
              r.farHi, r.farLo, r.fsynr0, r.watchedUs, r.restored ? "back as found" : "NOT as found", now.sctlr, now.ttbr0hi, now.ttbr0lo);
      return false;
    }
    smmuOn = true;
    sharedContext = externalReserved;
    hw.note("smmu: translation on in place: sctlr %08x tcr %08x tcr2 %08x ttbr0 %08x%08x mair0 %08x; fsr 0 for %u us of the display's "
            "own fetches", now.sctlr, now.tcr, now.tcr2, now.ttbr0hi, now.ttbr0lo, now.mair0, r.watchedUs);
    return true;
  }
  bool smmuStop(const char *why)
  {
    if (!smmuOn) return true;
    if (sharedContext) return false; // a shared root stays pinned for the boot
    SmmuIo io{hw};
    const bool ok = smmu::restoreBank(plan, found, io);
    const smmu::BankRegs now = smmu::readBank(io, plan.cb);
    hw.note("smmu: translation back as found (%s): %s (sctlr %08x ttbr0 %08x%08x tcr %08x)", why, ok ? "done" : "readback DIFFERS",
            now.sctlr, now.ttbr0hi, now.ttbr0lo, now.tcr);
    if (ok) smmuOn = false;
    return ok;
  }

  // The caller transfers the pin before installing PTEs. On failure the pin
  // is releasable only after an acknowledged cleanup.
  bool mapPages(unsigned s, unsigned count, const char **why)
  {
    if (!smmu::mapSlot(tables, s, pages, count, guardPa, [&](const void *p, size_t n) { hw.clean(p, n); }, why)) return false;
    SmmuIo io{hw};
    const uint32_t iova = smmu::windowIova(s);
    const Walk first = smmu::lookup(tables, iova), last = smmu::lookup(tables, iova + (count - 1) * 4096u + 4092u);
    const Walk guard = smmu::lookup(tables, iova + count * 4096u);
    const bool synced = syncPrimarySlot(io, s, count);
    if (!first.ok || first.pa != pages[0] || !last.ok || last.pa != pages[count - 1] + 4092 || !guard.ok || guard.pa != guardPa || !synced) {
      *why = synced ? "the window does not translate as written" : "TLB sync timeout";
      window(s).quarantined = !unmap(s);
      return false;
    }
    return true;
  }
  bool unmap(unsigned s)
  {
    SmmuIo io{hw};
    smmu::unmapSlot(tables, s, [&](const void *p, size_t n) { hw.clean(p, n); });
    return syncPrimarySlot(io, s, window(s).pages);
  }

  // Step 3: the test pattern at IOVA 0x10000000 for holdMs and back, then the minute's fault check, then the bank as found.
  bool pattern()
  {
    unsigned count = 0;
    void *cookie = nullptr;
    if (!hw.testBuffer(pages, smmu::kSlotPages - smmu::kGuardPages, &count, &cookie)) {
      hw.note("flip 3: no test buffer");
      return false;
    }
    const char *why = nullptr;
    slots.take(0, cookie, nullptr, cookie, count);
    if (!mapPages(0, count, &why)) {
      hw.note("flip 3: the test buffer not mapped: %s", why);
      if (!slots.slot[0].quarantined) releaseSlot(0);
      return false;
    }
    slots.pending = 0;
    const Latch a = flushTo(Target{smmu::slotIova(0), kSplashStride, true});
    const uint32_t f = fsr(), u = underruns();
    hw.note("flip 3: the test pattern (8 colour bars, a white border, a checker at the top left) at iova %#x (%u pages): %s in %u us, "
            "fsr %08x, underrun %s; held %u ms", smmu::slotIova(0), count, a.ok ? "latched" : "did NOT latch", a.us, f, u ? "SET" : "none",
            cfg.holdMs);
    if (!a.ok || (f & smmu::kFsrFaults) || (cfg.underrun && u)) {
      revert(!a.ok ? "the test pattern did not latch" : (f & smmu::kFsrFaults) ? "an SMMU fault on the test pattern" : "an underrun on the test pattern");
      return false;
    }
    slots.shown = 0;
    slots.pending = -1;
    hw.sleepMs(cfg.holdMs);
    const uint32_t f2 = fsr(), u2 = underruns();
    const Latch b = flushTo(Target{});
    hw.note("flip 3: back to the boot framebuffer: %s in %u us; fsr %08x, underrun %s while shown", b.ok ? "latched" : "did NOT latch", b.us,
            f2, u2 ? "SET" : "none");
    if (!b.ok || (f2 & smmu::kFsrFaults) || (cfg.underrun && u2)) {
      revert(!b.ok ? "the flip back did not latch" : (f2 & smmu::kFsrFaults) ? "an SMMU fault on the test pattern" : "an underrun on the test pattern");
      return false;
    }
    slots.shown = -1;
    if (!evict(0)) {
      fail("the test pattern's TLB invalidation timed out");
      return false;
    }
    hw.note("flip 3: translation stays on with the identity blocks for %u s, then the fault status again", cfg.minuteMs / 1000);
    hw.sleepMs(cfg.minuteMs);
    const uint32_t f3 = fsr(), u3 = underruns();
    const bool pass = !(f3 & smmu::kFsrFaults) && !(cfg.underrun && u3);
    hw.note("flip 3: after %u s: fsr %08x, underrun %s: %s", cfg.minuteMs / 1000, f3, u3 ? "SET" : "none", pass ? "pass" : "FAIL");
    if (!pass) {
      revert((f3 & smmu::kFsrFaults) ? "an SMMU fault with the identity table" : "an underrun with the identity table");
      return false;
    }
    smmuStop("step 3 done");
    return true;
  }

  // The steps of cfg.level, in order; a failure stops them. Level 4 ends ready to serve.
  bool ladder(const Survey &s, const SmmuSurvey &m, bool identityVerified, ReserveExternal reserveExternal = nullptr)
  {
    if (quarantined()) return false;
    st.windowStartUs = hw.nowUs();
    if (!pages) {
      hw.note("B1b: no page list (%u entries)", smmu::kSlotPages);
      return false;
    }
    if (!setup(s)) return false;
    if (interruptWanted()) hw.attachIrq();   // the DPU's enables are off and the MDSS line is low: attaching raises nothing
    const unsigned n = cfg.level == 1 ? (cfg.reflushes ? cfg.reflushes : 1) : 1;
    for (unsigned i = 1; i <= n; ++i) {
      if (!reflush(i, n)) return false;
      if (i < n) hw.sleepMs(1000);
    }
    if (cfg.level == 1) {
      hw.note("B1b step 1 passed: %u reflushes latched; the next image takes piano-dpu-flip=2", n);
      return true;
    }
    if (cfg.level == 2) {
      if (!shift()) return false;
      hw.note("B1b step 2 passed; the next image takes piano-dpu-flip=3");
      return true;
    }
    if (!smmuStart(m, identityVerified, cfg.level >= 4 ? reserveExternal : nullptr)) {
      fail("the SMMU bank was not taken");
      return false;
    }
    if (cfg.level == 3) {
      if (!pattern()) return false;
      hw.note("B1b step 3 passed; the next image takes piano-dpu-flip=4 with native-gop-display-flip=1");
      return true;
    }
    state = State::ready;
    hw.note("B1b: serving flips (NativeGopDisplay with native-gop-display-flip=1): %u windows, clean %u, latch timeout %u ms, watch %u s, "
            "vsync %s; a window's surface is prepared with its own direction (read-only only when refused)", smmu::kSlots, cfg.clean,
            cfg.latchMs, cfg.watchS, hw.irqLive() ? "interrupt" : "polled");
    return true;
  }

  // ------------------------------------------------------------------------------------------------------- the service
  smmu::Slot &window(unsigned s) { return s < smmu::kSlots ? slots.slot[s] : cursorSlots[s - smmu::kSlots]; }

  bool evict(unsigned s)
  {
    if (!unmap(s)) {
      slots.slot[s].quarantined = true;
      hw.note("flip: TLB invalidation timed out for window %u; keeping its pin", s);
      return false;
    }
    releaseSlot(s);
    return true;
  }
  void releaseSlot(unsigned s)
  {
    hw.surfaceRelease(slots.slot[s].cookie);
    slots.clear(s);
    cleanEpochs[s] = {};
    ++st.evictions;
  }
  uint32_t refuse(PianoDpuFlipRequest &r, uint32_t why)
  {
    ++st.refused[why < kPianoDpuFlipResults ? why : 0];
    ++st.windowRefused;
    r.result = why;
    summary(false);
    return why;
  }
  uint32_t flipSurface(PianoDpuFlipRequest &r, bool producerComplete = false, const overlay::CursorTarget *cursor = nullptr,
                       PianoDpuCursorResult *cursorResult = nullptr)
  {
    const uint64_t t0 = hw.nowUs();
    r.latchUs = r.workUs = 0;
    if (state != State::ready) return refuse(r, kPianoDpuFlipOff);
    const Need need = checkSurface(r);
    if (need.result != kPianoDpuFlipShown) return refuse(r, need.result);
    if (cfg.cleanSkip) {
      for (unsigned i = 0; i < smmu::kSlots; ++i)
        if (slots.slot[i].key == r.surface && slots.slot[i].key2 != r.memory) cleanEpochs[i] = {};
      if (!hw.surfaceBackingCurrent(r)) return refuse(r, kPianoDpuFlipStale);
    }
    int s = slots.find(r.surface, r.memory);
    uint64_t mapUs = 0;
    bool mapped = false;
    CleanPages before{};
    if (s < 0) {
      s = slots.victim();
      if (s < 0) return refuse(r, kPianoDpuFlipSlots);
      if (slots.slot[s].key && !evict(unsigned(s))) return refuse(r, kPianoDpuFlipMemory);
      const uint64_t length = hw.surfaceLength(r);
      if (r.offset + need.bytes > length || length > uint64_t(smmu::kSlotPages - smmu::kGuardPages) * 4096)
        return refuse(r, kPianoDpuFlipSize);
      unsigned count = 0;
      void *cookie = nullptr;
      const char *why = "?";
      if (!hw.surfaceMap(r, pages, smmu::kSlotPages - smmu::kGuardPages, &count, &cookie, &why)) {
        hw.note("flip: a %llux%llu surface not mapped: %s", (unsigned long long)r.width, (unsigned long long)r.height, why);
        return refuse(r, kPianoDpuFlipMemory);
      }
      if (uint64_t(count) * 4096 < r.offset + need.bytes) {
        hw.surfaceRelease(cookie);
        return refuse(r, kPianoDpuFlipSize);
      }
      if (cfg.cleanSkip) {
        const uint64_t start = hw.nowUs();
        before = hw.surfaceAttributes(pages, count);
        st.cleanCheckUs += hw.nowUs() - start;
      }
      slots.take(unsigned(s), r.surface, r.memory, cookie, count);
      if (!mapPages(unsigned(s), count, &why)) {
        hw.note("flip: a %llux%llu surface not mapped into window %d: %s", (unsigned long long)r.width, (unsigned long long)r.height, s, why);
        if (!slots.slot[s].quarantined) releaseSlot(unsigned(s));
        return refuse(r, kPianoDpuFlipMemory);
      }
      backingBytes[s] = length;
      cleanEpochs[s] = {};
      mapUs = hw.nowUs() - t0;
      mapped = true;
      ++st.maps;
      st.mapUs += mapUs;
    }
    const uint64_t c0 = hw.nowUs();
    auto action = CleanEpoch::Action::refused;
    if (cfg.cleanSkip) {
      if (hw.surfaceLength(r) != backingBytes[s] || r.offset + need.bytes > backingBytes[s]) {
        cleanEpochs[s] = {};
        ++st.cleanReasons[unsigned(CleanReason::backing)];
        return refuse(r, kPianoDpuFlipSize);
      }
      action = cleanForFlip(unsigned(s), r, need.bytes, producerComplete, mapped ? &before : nullptr);
      if (action == CleanEpoch::Action::refused) return refuse(r, kPianoDpuFlipClean);
      if (!hw.surfaceBackingCurrent(r)) {
        cleanEpochs[s] = {};
        return refuse(r, kPianoDpuFlipStale);
      }
    } else if (cfg.clean) {
      const bool cleaned = hw.surfaceClean(slots.slot[s].cookie, r.offset, need.bytes);
      st.cleanUs += hw.nowUs() - c0;
      if (cleaned) ++st.cleans;
      else {
        ++st.aliasFailures;
        if (cfg.clean >= 2) return refuse(r, kPianoDpuFlipClean);
        if (!st.uncleaned++) hw.note("flip: no cacheable alias of a surface to clean the caches with: flipped without (piano-dpu-clean=2 copies instead)");
      }
    }
    const uint64_t cleanUs = hw.nowUs() - c0;
    const Target t{smmu::slotIova(unsigned(s)) + uint32_t(r.offset), uint32_t(r.rowBytes), true};
    if (s == slots.shown && (!(cfg.cleanSkip || cursor) || sameTarget(current, t))) {
      if (cursor && !present(nullptr, 0, false, cursor, cursorResult).ok) {
        revert("a DMA4 cursor update did not latch");
        return refuse(r, kPianoDpuFlipLatch);
      }
      ++st.reshows;
      if (cfg.cleanSkip) st.recordCleanShown(action);
      if (cfg.cadenceS) ++cad.reshows;
      ++st.windowFlips;
      r.result = kPianoDpuFlipShown;
      r.workUs = uint32_t(hw.nowUs() - t0);
      st.workUs += r.workUs;
      st.copyUs += r.copyUs ? r.copyUs : 39000;
      if (cfg.cleanSkip) summary(false);
      return r.result;
    }
    slots.pending = s;
    uint32_t ringFrame = 0, ringLine = 0;
    if (ring.on()) {
      ringFrame = frames();
      ringLine = intf(1, kIntfLineCount);
    }
    const uint64_t p0 = hw.nowUs();
    const Latch l = flushTo(t, 0, cursor, cursorResult);
    r.latchUs = l.us;
    if (!l.ok) {
      revert("a flip did not latch");
      return refuse(r, kPianoDpuFlipLatch);
    }
    const uint32_t f = fsr(), u = underruns();
    if (f & smmu::kFsrFaults) {
      hw.note("flip: SMMU fault: fsr %08x far %08x%08x fsynr0 %08x", f, hw.smmuRd(plan.cb + smmu::kFarHi), hw.smmuRd(plan.cb + smmu::kFarLo),
              hw.smmuRd(plan.cb + smmu::kFsynr0));
      revert("an SMMU fault at a flip");
      return refuse(r, kPianoDpuFlipFault);
    }
    if (cfg.underrun && u) {
      hw.note("flip: underrun %08x at a flip", u);
      revert("an underrun at a flip");
      return refuse(r, kPianoDpuFlipUnderrun);
    }
    slots.shown = s;
    slots.pending = -1;
    const uint64_t work = p0 - t0;   // map + clean: the CPU's part (the latch is a wait)
    if (cfg.cadenceS) cadenceFlip(hw.nowUs(), t0, cleanUs, l.us, work);
    if (ring.on()) ringFlip(ringFrame, ringLine, l, work);
    r.result = kPianoDpuFlipShown;
    r.workUs = uint32_t(work);
    ++st.flips;
    if (cfg.cleanSkip) st.recordCleanShown(action);
    ++st.windowFlips;
    st.latchUs += l.us;
    if (l.us > st.latchMaxUs) st.latchMaxUs = l.us;
    st.workUs += work;
    st.copyUs += r.copyUs ? r.copyUs : 39000;
    if (st.flips <= cfg.detailFlips)
      hw.note("flip %llu: %llux%llu row %llu -> window %d iova %#x%s, clean %llu us, ctl%d flush %08x latched in %u us (%u vsync "
              "interrupts)", (unsigned long long)st.flips, (unsigned long long)r.width, (unsigned long long)r.height,
              (unsigned long long)r.rowBytes, s, t.base, mapped ? " (mapped now)" : "", (unsigned long long)cleanUs, path.ctl,
              path.flushMask, l.us, l.irqs);
    summary(false);
    return r.result;
  }
  // Back to the boot framebuffer (the caller copied a frame there).
  uint32_t toBoot(PianoDpuFlipRequest &r)
  {
    r.result = kPianoDpuFlipShown;
    r.latchUs = r.workUs = 0;
    if (!clearCursor()) return r.result = kPianoDpuFlipIndeterminate;
    if (state != State::ready || (slots.shown < 0 && !scalerStaged)) return r.result;
    const Latch l = flushTo(Target{}, scalerStaged ? overlay::makePlan({true, 0}).flush : 0);
    r.latchUs = l.us;
    if (!l.ok) {
      revert("the flip back to the boot framebuffer did not latch");
      r.result = scalerStaged ? kPianoDpuFlipIndeterminate : kPianoDpuFlipLatch;
      return r.result;
    }
    slots.shown = -1;
    ++st.toBoot;
    return r.result;
  }
  uint32_t request(PianoDpuFlipRequest &r, bool producerComplete = false)
  {
    if (r.size < sizeof(PianoDpuFlipRequest) || r.version != kPianoDpuFlipVersion) return r.result = kPianoDpuFlipVersionMismatch;
    if (quarantined()) {
      r.latchUs = r.workUs = 0;
      return r.result = kPianoDpuFlipIndeterminate;
    }
    if (needsNativeCopy()) return r.result = kPianoDpuFlipPaused;
    if (directBusy()) return r.result = kPianoDpuFlipPaused;
    return r.surface ? flipSurface(r, producerComplete) : toBoot(r);
  }

  bool directBusy() const { return directShown || directUncertain; }

  bool clearCursor()
  {
    if (!cursorShown.visible() && !cursorStaged) return true;
    if (quarantined()) return false;
    const overlay::CursorTarget hidden;
    if (present(nullptr, 0, false, &hidden, nullptr).ok) return true;
    revert("DMA4 cursor removal failed");
    return !quarantined();
  }

  bool cursorDisplay(bool on)
  {
    cursorDisplayOn = on;
    return on || clearCursor();
  }

  using CursorResult = PianoDpuCursorResult;

  bool cursorRoute()
  {
    if (!cursorBase.ok || !directCounterVerified || !bondedDirect()) return false;
    SmmuIo io{hw};
    const auto installed = smmu::wantRegs(plan, found, tables.pa);
    if (!(io.rd(plan.cb + smmu::kSctlr) & smmu::kSctlrM) ||
        io.rd(plan.cb + smmu::kTtbr0Lo) != installed.ttbr0lo || io.rd(plan.cb + smmu::kTtbr0Hi) != installed.ttbr0hi ||
        io.rd(plan.cb + smmu::kTcr) != installed.tcr ||
        (plan.stage == smmu::Stage::s1 && (io.rd(plan.cb + smmu::kTcr2) != installed.tcr2 ||
                                         (io.rd(plan.cb + smmu::kMair0) & 0xffu) != installed.mair0)) ||
        (io.rd(smmu::s2crOffset(plan.group)) & 0x300ffu) != plan.bank ||
        !smrCovers(io.rd(smmu::smrOffset(plan.group)), kStreamDpu))
      return false;
    auto base = cursorBase;
    if (cursorShown.visible()) {
      base.fetchActive |= overlay::kCursorFetch;
      base.pipeActive |= overlay::kCursorFetch;
      for (auto &lm : base.lm)
        lm.fg[overlay::kCursorStage] = {overlay::kCursorSource, overlay::kCursorBlend, overlay::kFullForegroundAlpha};
    }
    for (unsigned side = 0; side < 2; ++side) {
      const auto &p = path.pipe[side];
      const uint64_t b = kMdp + kPipes[side].base;
      if (p.pipe != side || p.offset[0] || p.multirect || (hw.rd(b + scaler::kMode) & scaler::kEnabled) ||
          hw.rd(b + kSrc0Addr) != current.base || (hw.rd(b + kYStride0) & 0xffffu) != current.stride ||
          hw.rd(b + kUnpack) != p.unpack || hw.rd(b + kOpMode) != p.opMode ||
          hw.rd(b + kSrcFormat) != (p.format[0] & ~(current.surface && path.alpha ? kFormatAlphaEnable : 0u))) return false;
    }
    return overlay::matchesSingleBase(base, unsigned(path.ctl), [&](uint64_t pa) { return hw.rd(pa); }, 0, overlay::kCursorFetch);
  }

  CursorResult mapCursor(PianoDpuCursorRequest &r, overlay::CursorTarget &next)
  {
    auto &g = r.glyph;
    if (g.format != kFourccBgra || g.planes > 1) return CursorResult::format;
    const overlay::Rect glyph{r.glyphX, r.glyphY, r.glyphW, r.glyphH};
    if (!g.width || !g.height || g.width > 128 || g.height > 128 ||
        g.rowBytes < g.width * 4 || g.rowBytes > 0xffff || g.rowBytes % kRowAlign || g.offset % kRowAlign ||
        !overlay::inside(glyph, uint32_t(g.width), uint32_t(g.height))) return CursorResult::size;
    next.rect = overlay::cursorRect(glyph, r.x, r.y);
    if (!next.visible()) return CursorResult::shown;
    constexpr unsigned maxPages = smmu::kCursorPages - smmu::kGuardPages;
    const uint64_t length = hw.surfaceLength(g), bytes = (g.height - 1) * g.rowBytes + g.width * 4;
    if (!g.memory) return CursorResult::mapping;
    if (length > maxPages * 4096u || g.offset > length || bytes > length - g.offset) return CursorResult::size;
    if (!hw.surfaceDirectCurrent(g, r.glyphSeed)) return CursorResult::mapping;
    const unsigned first = smmu::kSlots, end = first + smmu::kCursorSlots;
    unsigned s = end;
    for (unsigned i = first; i < end; ++i) {
      const auto &w = window(i);
      if (!w.quarantined && w.key == g.surface && w.key2 == g.memory) {
        s = i;
        break;
      }
    }
    if (s == end) {
      for (unsigned i = first; i < end; ++i)
        if (!window(i).quarantined && int(i) != cursorShown.slot) {
          s = i;
          if (!window(i).key) break;
        }
      if (s == end) return CursorResult::mapping;
      auto &w = window(s);
      if (w.key) {
        if (!unmap(s)) {
          w.quarantined = true;
          return CursorResult::mapping;
        }
        hw.surfaceRelease(w.cookie);
        w = {};
      }
      const char *why = nullptr;
      if (!hw.surfaceMap(g, pages, maxPages, &w.pages, &w.cookie, &why, nullptr, true)) return CursorResult::mapping;
      w.key = g.surface;
      w.key2 = g.memory;
      if (!w.pages || uint64_t(w.pages) * 4096 < g.offset + bytes || !mapPages(s, w.pages, &why)) {
        if (!w.quarantined) {
          hw.surfaceRelease(w.cookie);
          w = {};
        }
        return CursorResult::mapping;
      }
    }
    const auto &w = window(s);
    if (g.offset + bytes > uint64_t(w.pages) * 4096) return CursorResult::size;
    next.addr = smmu::windowIova(s) + uint32_t(g.offset);
    next.stride = uint32_t(g.rowBytes);
    next.slot = int(s);
    next.seed = r.glyphSeed;
    next.pixelsChanged = r.imageChanged || cursorShown.slot != next.slot || cursorShown.addr != next.addr ||
                         cursorShown.stride != next.stride || cursorShown.seed != next.seed;
    if (next.pixelsChanged && !hw.surfaceDirectClean(tables.windowL3(s), w.pages, bytes, g.offset)) return CursorResult::clean;
    if (!hw.surfaceDirectCurrent(g, r.glyphSeed)) return CursorResult::mapping;
    const bool sameSurface = cursorShown.visible() && window(unsigned(cursorShown.slot)).key == g.surface;
    r.newSurface = !sameSurface;
    r.newSeed = sameSurface && next.seed != cursorShown.seed;
    r.cacheMode = hw.surfaceCacheMode(w.cookie);
    return CursorResult::shown;
  }

  CursorResult requestCursor(PianoDpuCursorRequest &r)
  {
    using R = CursorResult;
    const auto refuseCursor = [&](R reason) {
      clearCursor();
      return r.result = reason;
    };
    r.flushed = r.moved = false;
    r.newSurface = r.newSeed = false;
    r.cacheMode = 0;
    if (r.op != PianoDpuCursorOp::update) {
      const bool ok = r.op == PianoDpuCursorOp::clear ? clearCursor() : cursorDisplay(r.op == PianoDpuCursorOp::displayOn);
      return r.result = ok ? R::shown : R::readback;
    }
    if (!cursorDisplayOn || quarantined() || needsNativeCopy()) return refuseCursor(R::paused);
    if (directBusy() || (cfg.dpHoldsPipe && cfg.dpHoldsPipe(overlay::kCursorPipe))) return refuseCursor(R::direct);
    if (current.scale.scaled() || scalerStaged) return refuseCursor(R::scaled);
    if (state != State::ready || !smmuOn) return refuseCursor(R::off);
    if (cursorShown.visible() && !overlay::cursorStageReads(hw, path.flushPa() - kCtlFlush, true))
      return refuseCursor(R::readback);
    if (!cursorRoute()) return refuseCursor(R::route);
    overlay::CursorTarget next;
    if (r.glyph.surface) {
      const R result = mapCursor(r, next);
      if (result != R::shown) return refuseCursor(result);
    }
    const uint32_t mask = overlay::cursorFlush(cursorShown, next);
    const bool moved = mask == overlay::kCursorFlush && cursorShown.addr == next.addr && cursorShown.seed == next.seed &&
                       cursorShown.rect.dst != next.rect.dst;
    r.result = R::shown;
    if (r.flipFrame) {
      if (flipSurface(r.frame, r.producerComplete, &next, &r.result) != kPianoDpuFlipShown) {
        const auto reason = r.frame.result == kPianoDpuFlipFault ? R::fault :
                            r.frame.result == kPianoDpuFlipUnderrun ? R::underrun :
                            r.frame.result == kPianoDpuFlipLatch && r.result == R::shown ? R::latch :
                            r.result == R::shown ? R::frame : r.result;
        return refuseCursor(reason);
      }
    } else if (!present(nullptr, 0, false, &next, &r.result).ok) {
      return refuseCursor(r.result);
    }
    if (mask) {
      if (fsr() & smmu::kFsrFaults) {
        revert("an SMMU fault at a DMA4 cursor swap");
        return refuseCursor(R::fault);
      }
      if (cfg.underrun && underruns()) {
        revert("an underrun at a DMA4 cursor swap");
        return refuseCursor(R::underrun);
      }
    }
    r.flushed = mask != 0;
    r.moved = moved;
    return r.result;
  }

  // Explicit step 5, before serving any client. The test buffer is already
  // written and cleaned by the same boot-pattern allocator as step 3.
  bool cursorProbe()
  {
    if (!cursorRoute()) {
      hw.note("B1b step 5: DMA4 cursor route refused");
      return false;
    }
    constexpr unsigned s = smmu::kSlots;
    auto &w = window(s);
    if (!hw.testBuffer(pages, smmu::kCursorPages - smmu::kGuardPages, &w.pages, &w.cookie, true)) {
      hw.note("B1b step 5: DMA4 test glyph allocation failed");
      return false;
    }
    w.key = w.cookie;
    const char *why = nullptr;
    if (!mapPages(s, w.pages, &why)) {
      hw.note("B1b step 5: DMA4 test glyph mapping failed: %s", why);
      if (!w.quarantined) {
        hw.surfaceRelease(w.cookie);
        w = {};
      }
      return false;
    }
    const int32_t positions[] = {overlay::kSeam - 128, overlay::kSeam - 64, kPanelWidth - 64};
    bool pass = true;
    for (int32_t x : positions) {
      const overlay::CursorTarget next{overlay::cursorRect({0, 0, 128, 128}, x, kPanelHeight / 2 - 64),
                                       smmu::windowIova(s), 512, 0, int(s)};
      const Latch l = present(nullptr, 0, false, &next, nullptr);
      if (l.ok) hw.sleepMs(1000);
      const uint32_t f = fsr(), u = underruns();
      hw.note("B1b step 5: DMA4 x=%d %s fsr=%08x underrun=%08x", x, l.ok ? "latched" : "failed", f, u);
      pass = l.ok && !(f & smmu::kFsrFaults) && !u;
      if (!pass) break;
    }
    const bool hidden = clearCursor();
    if (hidden && w.key) {
      if (unmap(s)) {
        hw.surfaceRelease(w.cookie);
        w = {};
      } else {
        w.quarantined = true;
        pass = false;
      }
    }
    return pass && hidden && state == State::ready;
  }

  // The caller has prepared the shadow pixels. Neither a timed-out flip nor
  // a timed-out return to shadow makes either window safe to unwire.
  uint32_t retireDirect(PianoDpuFlipRequest &r)
  {
    if (!directBusy()) return r.result = kPianoDpuFlipShown;
    if (!directShadowLatched) {
      const auto base = directBasePlan(directUncertain ? directFlush : 0);
      if (!base.ok || base.baseStage != directStage) return r.result = kPianoDpuFlipIndeterminate;
      // Drain old fault indications, then require a clean bonded shadow handoff.
      underruns();
      SmmuIo io{hw};
      smmu::clearFault(io, plan.cb);
      const Latch l = flushTo(Target{}, directFlush);
      r.latchUs = l.us;
      if (!l.ok || (fsr() & smmu::kFsrFaults) || underruns())
        return holdDirect(r);
      directShadowLatched = true;
    }
    const int shown = slots.shown, pending = slots.pending;
    for (unsigned i = 0; i < smmu::kSlots; ++i) {
      if (!slots.slot[i].key || (int(i) != shown && int(i) != pending && !slots.slot[i].quarantined)) continue;
      if (!evict(i)) return holdDirect(r);
    }
    slots.shown = slots.pending = -1;
    directShadowLatched = directShown = directUncertain = false;
    ++st.toBoot;
    return r.result = kPianoDpuFlipShown;
  }

  uint32_t holdDirect(PianoDpuFlipRequest &r)
  {
    directUncertain = directFailed = true;
    return r.result = kPianoDpuFlipIndeterminate;
  }

  uint32_t rejectDirect(PianoDpuFlipRequest &r, unsigned slot, uint32_t reason)
  {
    return evict(slot) ? r.result = reason : holdDirect(r);
  }

  overlay::Plan directBasePlan(uint32_t allowedPending = 0)
  {
    if (!directCounterVerified || !path.ok || path.ctl < 0 || path.count != 2 || cfg.flush || !bondedDirect()) return {};
    const auto read = [&](uint64_t pa) { return hw.rd(pa); };
    const uint32_t selector = 0x4140;
    unsigned stage = 0;
    const uint64_t lm = kMdp + kLmBase;
    if (read(lm + kLmBgSrcSel) != selector) {
      while (stage < kLmStages && read(lm + lmStage(stage) + kLmFgSrcSel) != selector) ++stage;
      if (stage == kLmStages) return {};
      ++stage;
    }
    const auto base = overlay::makePlan({true, stage}, 0, nullptr, current.scale);
    if (!overlay::matchesSingleBase(base, unsigned(path.ctl), read, allowedPending)) return {};
    for (unsigned i = 0; i < 2; ++i) {
      const auto &p = path.pipe[i];
      const uint64_t b = kMdp + kPipes[i].base;
      const uint32_t format = p.format[0] & ~(current.surface && path.alpha ? kFormatAlphaEnable : 0);
      const uint32_t op = p.opMode | (current.scale.scaled() ? scaler::kPixelExtensionOverride : 0);
      if (p.pipe != i || p.multirect || p.offset[0] || read(b + kUnpack) != p.unpack ||
          read(b + kOpMode) != op) return {};
      if (!allowedPending && (read(b + kSrc0Addr) != current.base || read(b + kSrcFormat) != format ||
                              (read(b + kYStride0) & 0xffffu) != current.stride)) return {};
    }
    return base;
  }

  uint32_t requestScale(PianoDpuFlipRequest &r, bool prepare)
  {
    r.latchUs = r.workUs = 0;
    if (r.size < sizeof(r) || r.version != kPianoDpuScaleVersion)
      return r.result = kPianoDpuFlipVersionMismatch;
    if (quarantined()) return r.result = kPianoDpuFlipIndeterminate;
    if (needsNativeCopy()) return r.result = kPianoDpuFlipPaused;
    if (!cfg.scaler || state != State::ready) return r.result = kPianoDpuFlipOff;
    if (!clearCursor()) return r.result = kPianoDpuFlipIndeterminate;
    const auto reject = [&](const char *why) {
      if (!scalerRefusalLogged) {
        scalerRefusalLogged = true;
        hw.note("RGB scaler refused: %s; using legacy presentation", why);
      }
      return r.result = kPianoDpuFlipPlan;
    };
    if (r.surface || r.width > UINT32_MAX || r.height > UINT32_MAX)
      return reject("invalid splash request");
    const overlay::BaseSize size{uint32_t(r.width), uint32_t(r.height)};
    const uint32_t stride = overlay::scaledStride(size);
    if (!stride || r.rowBytes != stride)
      return reject("geometry, pitch or splash bounds");
    if (directBusy())
      return reject("direct lease still active");
    const Target next{uint32_t(kSplash), stride, false, size};
    if (sameTarget(next, current)) {
      for (unsigned side = 0; side < 2; ++side) {
        const uint64_t pipe = kMdp + kPipes[side].base;
        if (hw.rd(pipe + scaler::kMode) != scaler::kRgbBilinear8 ||
            hw.rd(pipe + kSrcSize) != overlay::baseRect(side, size).srcSize() || hw.rd(pipe + kSrc0Addr) != kSplash) {
          revert("the active RGB scaler state was lost");
          return r.result = scalerStaged ? kPianoDpuFlipIndeterminate : kPianoDpuFlipPlan;
        }
      }
      return r.result = kPianoDpuFlipShown;
    }
    const auto base = directBasePlan();
    if (!base.ok)
      return reject("unqualified bonded VIG0/VIG1 crossbar");
    if (!scalerSaved) {
      for (unsigned side = 0; side < 2; ++side) {
        if (hw.rd(kMdp + kPipes[side].base + scaler::kMode) & scaler::kEnabled)
          return reject("firmware scaler already enabled");
        inheritedScaler[side] = scaler::read(hw, side);
      }
      scalerSaved = true;
    }
    if (prepare) return r.result = kPianoDpuFlipShown;

    underruns();
    const Latch l = flushTo(next, base.flush);
    r.latchUs = l.us;
    if (!l.ok || (fsr() & smmu::kFsrFaults) || (cfg.underrun && underruns())) {
      revert("the RGB scaler flip did not latch cleanly");
      return r.result = scalerStaged ? kPianoDpuFlipIndeterminate : kPianoDpuFlipLatch;
    }
    slots.shown = -1;
    ++st.toBoot;
    for (unsigned side = 0; side < 2; ++side) {
      const auto got = scaler::read(hw, side);
      if (!(got == scaler::rgb(overlay::baseRect(side, size), path.pipe[side].opMode))) {
        revert("the RGB scaler register readback differed");
        return r.result = scalerStaged ? kPianoDpuFlipIndeterminate : kPianoDpuFlipPlan;
      }
      hw.note("RGB scaler VIG%u: SRC_SIZE=%08x SRC_XY=%08x OUT_SIZE=%08x OUT_XY=%08x PHASE=%08x/%08x OP=%08x",
              side, got.value[0], got.value[1], got.value[2], got.value[3],
              hw.rd(kMdp + kPipes[side].base + scaler::kStepX), hw.rd(kMdp + kPipes[side].base + scaler::kStepY),
              got.value[scaler::kRegisterCount - 1]);
    }
    hw.note("RGB scaler latched: %ux%u pitch %u, CTL%d flush %#x, %u us", size.width, size.height, stride, path.ctl, base.flush, l.us);
    return r.result = kPianoDpuFlipShown;
  }

  uint32_t requestDirect(PianoDpuDirectRequest &request)
  {
    auto &r = request.flip;
    r.latchUs = r.workUs = 0;
    if (r.size < sizeof(request) || r.version != kPianoDpuDirectVersion) return r.result = kPianoDpuFlipVersionMismatch;
    if (quarantined()) return r.result = kPianoDpuFlipIndeterminate;
    if (needsNativeCopy()) return r.result = kPianoDpuFlipPaused;
    if (!cfg.directScanout) return r.result = kPianoDpuFlipOff;
    if (!clearCursor()) return r.result = kPianoDpuFlipIndeterminate;
    if (!r.surface) return retireDirect(r);
    if (directUncertain) return r.result = kPianoDpuFlipIndeterminate;
    if (state != State::ready || !smmuOn || directFailed)
      return r.result = kPianoDpuFlipOff;
    if (!request.lease || !hw.surfaceDirectProducer(request)) return r.result = kPianoDpuFlipFence;
    if (!overlay::singleBaseSwap(request.activeSlots, request.changedSlots)) return r.result = kPianoDpuFlipPlan;
    const Need need = checkSurface(r, kPianoDpuDirectVersion);
    if (need.result != kPianoDpuFlipShown) return r.result = need.result;
    if (r.width != kPanelWidth || r.height != kPanelHeight) return r.result = kPianoDpuFlipSize;
    const auto base = directBasePlan();
    if (!base.ok) return r.result = kPianoDpuFlipPlan;
    if (!hw.surfaceDirectCurrent(r, request.seed)) return r.result = kPianoDpuFlipStale;

    const uint64_t t0 = hw.nowUs(), length = hw.surfaceLength(r);
    if (r.offset + need.bytes > length || length > uint64_t(smmu::kSlotPages - smmu::kGuardPages) * 4096)
      return r.result = kPianoDpuFlipSize;
    const int old = slots.shown;
    if (old >= 0 && (slots.slot[old].key == r.surface || slots.slot[old].key2 == r.memory))
      return r.result = kPianoDpuFlipStale;
    const int s = slots.victim();
    if (s < 0) return r.result = kPianoDpuFlipSlots;
    const auto index = unsigned(s);
    directFlush = overlay::transition({}, base).flush;
    directStage = base.baseStage;
    if (slots.slot[index].key && !evict(index)) return holdDirect(r);
    unsigned count = 0;
    void *cookie = nullptr;
    const char *why = nullptr;
    if (!hw.surfaceMap(r, pages, smmu::kSlotPages - smmu::kGuardPages, &count, &cookie, &why, request.lease))
      return r.result = kPianoDpuFlipMemory;
    if (uint64_t(count) * 4096 < length) {
      hw.surfaceRelease(cookie);
      return r.result = kPianoDpuFlipSize;
    }
    slots.take(index, r.surface, r.memory, cookie, count);
    if (!mapPages(index, count, &why)) {
      if (slots.slot[index].quarantined) return holdDirect(r);
      releaseSlot(index);
      return r.result = kPianoDpuFlipMemory;
    }
    backingBytes[index] = length;
    if (!hw.surfaceDirectClean(tables.slotL3(index), count, length))
      return rejectDirect(r, index, kPianoDpuFlipClean);
    if (!hw.surfaceDirectProducer(request))
      return rejectDirect(r, index, kPianoDpuFlipFence);
    if (!hw.surfaceDirectCurrent(r, request.seed))
      return rejectDirect(r, index, kPianoDpuFlipStale);
    slots.pending = s;
    r.workUs = uint32_t(hw.nowUs() - t0);
    const auto l = flushTo({smmu::slotIova(index) + uint32_t(r.offset), uint32_t(r.rowBytes), true}, directFlush);
    r.latchUs = l.us;
    if (!l.ok || (fsr() & smmu::kFsrFaults) || underruns() || !hw.surfaceDirectProducer(request))
      return holdDirect(r);

    slots.shown = s;
    slots.pending = -1;
    directShown = true;
    if (old >= 0 && !evict(unsigned(old))) return holdDirect(r);
    ++st.flips;
    return r.result = kPianoDpuFlipShown;
  }

  // The watch while a surface is shown (the caller's thread, every cfg.watchS): a fault or an underrun reverts. Also the summary.
  void watch()
  {
    if (quarantined()) return;
    if (state == State::ready && (slots.shown >= 0 || current.scale.scaled() || cursorShown.visible())) {
      const uint32_t f = fsr(), u = underruns();
      if (f & smmu::kFsrFaults) {
        hw.note("watch: SMMU fault: fsr %08x far %08x%08x fsynr0 %08x", f, hw.smmuRd(plan.cb + smmu::kFarHi), hw.smmuRd(plan.cb + smmu::kFarLo),
                hw.smmuRd(plan.cb + smmu::kFsynr0));
        if (directShown) directUncertain = directFailed = true;
        else watchRevert("an SMMU fault while a surface was shown");
      } else if (cfg.underrun && u) {
        hw.note("watch: underrun %08x while a surface was shown", u);
        if (directShown) directUncertain = directFailed = true;
        else watchRevert("an underrun while a surface was shown");
      }
    }
    summary(false);
  }
  bool watching() const
  {
    return !quarantined() && state == State::ready && (slots.shown >= 0 || current.scale.scaled() || cursorShown.visible()) && cfg.watchS;
  }

  bool finishNativeCopy()
  {
    if (quarantined()) return false;
    if (!needsNativeCopy()) return true;
    // The native geometry latched with the mixers blank. Check the fetch
    // address and pitch as well as the restored scaler words before revealing it.
    bool native = sameTarget(current, Target{});
    for (unsigned side = 0; side < 2; ++side) {
      const uint64_t pipe = kMdp + kPipes[side].base;
      native &= hw.rd(pipe + kSrc0Addr) == kSplash && (hw.rd(pipe + kYStride0) & 0xffffu) == kSplashStride &&
                scaler::read(hw, side) == inheritedScaler[side];
    }
    if (!native || !setMixerBlank(false)) {
      quarantine();
      return false;
    }
    __atomic_store_n(&nativeCopyPending, false, __ATOMIC_RELEASE);
    return true;
  }

  // piano-dpu-flip-ring: the record of one latched flip of a new surface, after its fault and underrun checks. The line and the
  // time are read next to each other (a reader takes the wake-up delay out with the line), then the frame.
  void ringFlip(uint32_t frameBefore, uint32_t lineBefore, const Latch &l, uint64_t work)
  {
    const uint32_t lineAfter = intf(1, kIntfLineCount);
    const uint64_t us = hw.nowUs();
    const uint32_t frameAfter = frames();
    const uint32_t h = intf(1, kIntfHsyncCtl) >> 16, period = intf(1, kIntfVsyncPeriod);
    __atomic_store_n(&ring.lines, h ? period / h : 0, __ATOMIC_RELAXED);
    ring.record(flipring::Entry{us, frameBefore, frameAfter, flipring::line16(lineBefore), flipring::line16(lineAfter), l.us,
                                work > UINT32_MAX ? UINT32_MAX : uint32_t(work), l.irqs});
  }
  // piano-dpu-cadence: one latched flip of a new surface at latchedUs (just after its latch: the presented time to within the wake-up),
  // whose request reached the flip at arrivedUs (after the caller's GPU fence wait): arrive = arrivedUs - the previous latch, so a
  // late frame (the producer's) and a slow flip (map, clean, the latch wait: ours) tell apart.
  void cadenceFlip(uint64_t latchedUs, uint64_t arrivedUs, uint64_t cleanUs, uint64_t latchUs, uint64_t workUs)
  {
    if (!cad.windowStartUs) cad.reset(latchedUs);
    if (cad.lastLatchUs) {
      const uint64_t d = latchedUs - cad.lastLatchUs;
      if (d < Cadence::kGapUs) {
        cad.interval.add(d);
        if (arrivedUs >= cad.lastLatchUs) cad.arrive.add(arrivedUs - cad.lastLatchUs);
      } else {
        ++cad.gaps;
      }
    }
    cad.lastLatchUs = latchedUs;
    ++cad.flips;
    cad.clean.add(cleanUs);
    cad.latch.add(latchUs);
    cad.work.add(workUs);
    cadenceReport(false);
  }
  // "cadence N:" every cfg.cadenceS s with flips in it (or force with any): the intervals' percentiles and bands, new frames per second;
  // then "cadence N cpu:": the clean's, the latch wait's, the CPU part's and the arrival's percentiles. Values in us; bands <=9.5,
  // 9.5-12.5, 12.5-18, 18-26, 26-35, >35 ms.
  void cadenceReport(bool force)
  {
    const uint64_t now = hw.nowUs();
    if (!cfg.cadenceS || !cad.windowStartUs || !cad.flips) return;
    const uint64_t span = now - cad.windowStartUs;
    if (!force && span < uint64_t(cfg.cadenceS) * 1000000) return;
    uint64_t band[6];
    cad.interval.bands(band);
    const Hist &i = cad.interval;
    // Two lines, each well under the console's 256-byte line (gpu-hz120-1: one 400-byte line lost its tail on the console).
    ++cad.lines;
    hw.note("cadence %llu: %llu ms: %llu flips (%llu.%01llu/s), %llu again, %llu gaps; iv n %llu p50 %llu p95 %llu p99 %llu max %llu mean %llu us; "
            "bands %llu/%llu/%llu/%llu/%llu/%llu; thr %u",
            (unsigned long long)cad.lines, (unsigned long long)(span / 1000), (unsigned long long)cad.flips,
            (unsigned long long)(span ? cad.flips * 1000000 / span : 0), (unsigned long long)(span ? cad.flips * 10000000 / span % 10 : 0),
            (unsigned long long)cad.reshows, (unsigned long long)cad.gaps, (unsigned long long)i.n, (unsigned long long)i.pct(500),
            (unsigned long long)i.pct(950), (unsigned long long)i.pct(990), (unsigned long long)i.maxUs,
            (unsigned long long)(i.n ? i.sumUs / i.n : 0), (unsigned long long)band[0], (unsigned long long)band[1],
            (unsigned long long)band[2], (unsigned long long)band[3], (unsigned long long)band[4], (unsigned long long)band[5],
            __atomic_load_n(&cfg.cleanThreads, __ATOMIC_ACQUIRE));
    hw.note("cadence %llu cpu: clean p50 %llu p95 %llu; latch p50 %llu p95 %llu; work p50 %llu p95 %llu p99 %llu; arrive p50 %llu p95 %llu "
            "p99 %llu us",
            (unsigned long long)cad.lines, (unsigned long long)cad.clean.pct(500), (unsigned long long)cad.clean.pct(950),
            (unsigned long long)cad.latch.pct(500), (unsigned long long)cad.latch.pct(950), (unsigned long long)cad.work.pct(500),
            (unsigned long long)cad.work.pct(950), (unsigned long long)cad.work.pct(990), (unsigned long long)cad.arrive.pct(500),
            (unsigned long long)cad.arrive.pct(950), (unsigned long long)cad.arrive.pct(990));
    if (cfg.latch2Stage)
      hw.note("cadence %llu latch timer (boot totals): coarse %llu fine %llu overshoots %llu",
              (unsigned long long)cad.lines, (unsigned long long)latchCoarseSleeps, (unsigned long long)latchFineSleeps,
              (unsigned long long)latchCoarseOvershoots);
    cad.reset(now);
  }

  // At most one line per cfg.summaryS, and only when something happened in it (or force).
  void summary(bool force)
  {
    if (force) cadenceReport(true);
    const uint64_t now = hw.nowUs();
    if (!force && (now - st.windowStartUs < uint64_t(cfg.summaryS) * 1000000 || (!st.windowFlips && !st.windowRefused))) return;
    const uint64_t saved = st.copyUs > st.workUs ? st.copyUs - st.workUs : 0;
    hw.note("flips: %llu in the last %llu s (%llu in all: latch mean %llu us max %llu us; %llu shown again; %llu maps mean %llu us; "
            "%llu cleans mean %llu us, %llu without; %llu back to the boot framebuffer); refused: format %llu planes %llu size %llu stride %llu "
            "align %llu memory %llu slots %llu clean %llu off %llu; copies avoided %llu, CPU time saved ~%llu ms (copies at %llu us mean "
            "minus %llu ms of flip work); vsync interrupts %llu (%s); state %s",
            (unsigned long long)st.windowFlips, (unsigned long long)((now - st.windowStartUs) / 1000000), (unsigned long long)st.flips,
            (unsigned long long)(st.flips ? st.latchUs / st.flips : 0), (unsigned long long)st.latchMaxUs, (unsigned long long)st.reshows,
            (unsigned long long)st.maps, (unsigned long long)(st.maps ? st.mapUs / st.maps : 0), (unsigned long long)st.cleans,
            (unsigned long long)(st.cleans ? st.cleanUs / st.cleans : 0), (unsigned long long)st.uncleaned, (unsigned long long)st.toBoot,
            (unsigned long long)st.refused[kPianoDpuFlipFormat], (unsigned long long)st.refused[kPianoDpuFlipPlanes],
            (unsigned long long)st.refused[kPianoDpuFlipSize], (unsigned long long)st.refused[kPianoDpuFlipStride],
            (unsigned long long)st.refused[kPianoDpuFlipAlign], (unsigned long long)st.refused[kPianoDpuFlipMemory],
            (unsigned long long)st.refused[kPianoDpuFlipSlots], (unsigned long long)st.refused[kPianoDpuFlipClean],
            (unsigned long long)st.refused[kPianoDpuFlipOff], (unsigned long long)(st.flips + st.reshows), (unsigned long long)(saved / 1000),
            (unsigned long long)(st.flips + st.reshows ? st.copyUs / (st.flips + st.reshows) : 0), (unsigned long long)(st.workUs / 1000),
            (unsigned long long)hw.irqCount(), hw.irqLive() ? "live" : "polled",
            state == State::ready ? "serving" : state == State::failed ? "off for the boot (copies)" : "not serving");
    st.formatClean([&](auto... args) { hw.note(args...); });
    st.windowStartUs = now;
    st.windowFlips = st.windowRefused = 0;
  }

  // ------------------------------------------------------------------------------------------------------- the safety
  // No flip from now on (nothing on the panel to undo).
  void fail(const char *why)
  {
    if (state != State::failed) hw.note("B1b off for the boot: %s", why);
    state = State::failed;
    failure = why;
  }
  // The boot framebuffer back, then (once latched) the translation as found and the surfaces let go; flips off for the boot.
  void revert(const char *why)
  {
    hw.note("revert: %s: the pipes back to the boot framebuffer", why);
    fail(why);
    const bool hasCursor = cursorShown.visible() || cursorStaged;
    const overlay::CursorTarget hidden;
    const Latch l = flushTo(Target{}, scalerStaged ? overlay::makePlan({true, 0}).flush : 0, hasCursor ? &hidden : nullptr);
    if (!l.ok) {
      if (scalerStaged || hasCursor) quarantine();
      hw.note("revert: the boot framebuffer did NOT latch (flush %08x after %u us): translation and windows left as they are", l.flush, l.us);
      return;
    }
    slots.shown = slots.pending = -1;
    const bool restored = smmuStop("revert");
    for (unsigned i = 0; i < smmu::kSlots; ++i) {
      if (!slots.slot[i].key) continue;
      if (restored) releaseSlot(i);
      else evict(i);
    }
    for (unsigned i = smmu::kSlots; i < smmu::kSlots + smmu::kCursorSlots; ++i) {
      auto &w = window(i);
      if (!w.key) continue;
      if (restored || unmap(i)) {
        hw.surfaceRelease(w.cookie);
        w = {};
      } else {
        w.quarantined = true;
      }
    }
    writeEn(baseEn);
    hw.note("revert: done in %u us: the boot framebuffer on the panel, the translation %s, acknowledged windows released; copies from now on", l.us,
            restored ? "back as found" : "left on (identity)");
  }

 private:
  bool setMixerBlank(bool blank)
  {
    vsyncOn();
    for (const auto &lm : savedMixer) {
      hw.wr(lm.border, blank ? 0 : lm.color0);
      hw.wr(lm.border + (kLmBorder1 - kLmBorder0), blank ? 0 : lm.color1);
      hw.wr(lm.source, blank ? overlay::kNoSource : lm.selector);
    }
    hw.barrier();
    hw.wr(path.flushPa(), (1u << 17) | (1u << kLmFlushBit[0]) | (1u << kLmFlushBit[1]));
    hw.barrier();
    const auto l = waitDirectLatch(scalerLatchLimitUs());
    vsyncOff();
    bool confirmed = l.ok;
    for (const auto &lm : savedMixer)
      confirmed &= hw.rd(lm.source) == (blank ? overlay::kNoSource : lm.selector) &&
                   hw.rd(lm.border) == (blank ? 0 : lm.color0) &&
                   hw.rd(lm.border + (kLmBorder1 - kLmBorder0)) == (blank ? 0 : lm.color1);
    return confirmed;
  }

  void watchRevert(const char *why)
  {
    if (current.scale.scaled()) {
      const auto base = directBasePlan();
      if (base.ok) {
        const uint32_t source = base.baseStage ? lmStage(base.baseStage - 1) + kLmFgSrcSel : kLmBgSrcSel;
        for (unsigned side = 0; side < 2; ++side) {
          const uint64_t lm = kMdp + kLmBase + side * kLmStride;
          savedMixer[side] = {lm + source, lm + kLmBorder0, hw.rd(lm + source), hw.rd(lm + kLmBorder0), hw.rd(lm + kLmBorder1)};
        }
      }
      if (!base.ok || !setMixerBlank(true)) {
        fail("scaled watchdog could not confirm blank scanout");
        quarantine();
        return;
      }
      __atomic_store_n(&nativeCopyPending, true, __ATOMIC_RELEASE);
    }
    revert(why);
  }

  CleanEpoch::Action cleanForFlip(unsigned s, const PianoDpuFlipRequest &r, uint64_t bytes, bool producerComplete, const CleanPages *before)
  {
    const smmu::Slot &slot = slots.slot[s];
    const uint64_t *ptes = tables.slotL3(s);
    const bool reportMap = before && st.maps <= cfg.detailFlips;
    uint32_t mode = 0;
    CleanPages after{};
    const auto verify = [&] {
      const uint64_t start = hw.nowUs();
      mode = hw.surfaceCacheMode(slot.cookie);
      if (reportMap || mode == kSurfaceWriteCombined) after = hw.surfaceAttributes(ptes, slot.pages);
      st.cleanCheckUs += hw.nowUs() - start;
      return cleanEligibility(mode, after);
    };
    CleanReason reason = CleanReason::eligible;
    if (cfg.forceFullClean) reason = CleanReason::forced;
    else if (!producerComplete) reason = CleanReason::handoff;
    if (reason == CleanReason::eligible) reason = verify();
    else if (reportMap) verify();
    if (reason == CleanReason::eligible && before && !before->allWriteCombined()) reason = CleanReason::attributes;
    const CleanPages mappedAttributes = after;
    const auto clean = [&](bool wholeBacking) {
      const uint64_t start = hw.nowUs();
      const bool ok = hw.surfaceCleanPhysical(ptes, wholeBacking ? 0 : r.offset, wholeBacking ? backingBytes[s] : bytes);
      st.cleanUs += hw.nowUs() - start;
      if (ok) ++st.cleans;
      else ++st.cleanFailures;
      return ok;
    };
    const auto result = cleanEpochs[s].prepare(reason, clean, verify, [&] { hw.barrier(); });
    if (result.reason != CleanReason::eligible) ++st.cleanReasons[unsigned(result.reason)];
    if (reportMap)
      hw.note("clean map %llu: span %u off %u row %u mode %#x WC/other/unknown %u/%u/%u -> %u/%u/%u init %u reason %s",
              static_cast<unsigned long long>(st.maps), unsigned(backingBytes[s]), unsigned(r.offset), unsigned(r.rowBytes), mode,
              before->wc, before->other, before->unknown, mappedAttributes.wc, mappedAttributes.other, mappedAttributes.unknown,
              result.action == CleanEpoch::Action::initialized, cleanReasonName(result.reason));
    return result.action;
  }

  struct SmmuIo {
    Hw &hw;
    uint32_t rd(uint32_t off) { return hw.smmuRd(off); }
    void wr(uint32_t off, uint32_t v) { hw.smmuWr(off, v); }
    void wr64(uint32_t off, uint64_t v) { hw.smmuWr64(off, v); }
    void barrier() { hw.barrier(); }
    void delayUs(uint32_t us) { hw.delayUs(us); }
  };
  bool syncPrimarySlot(SmmuIo &io, unsigned slot, unsigned count)
  {
    if (!sharedContext) return smmu::tlbSync(io, plan.cb);
    return smmu::invalidateLeaves(io, plan, smmu::installedAsid(found.ttbr0hi), smmu::windowIova(slot),
                                  count + smmu::kGuardPages);
  }
  static const char *routeName(Route r)
  {
    return r == Route::bankOff ? "bank-off" : r == Route::bankOn ? "bank-on" : r == Route::bypass ? "bypass" : r == Route::none ? "none"
           : r == Route::unread ? "unread" : r == Route::fault ? "fault" : r == Route::bankUnread ? "bank unread" : "other";
  }
};

}  // namespace flip
}  // namespace pianodpu
