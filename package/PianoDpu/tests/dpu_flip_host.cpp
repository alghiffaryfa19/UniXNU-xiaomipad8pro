// SPDX-License-Identifier: GPL-2.0-or-later
// Host test of PianoDpu's B1b (DpuSmmu.h, DpuFlip.h) against models:
//   - RAM: the table buffer as the CPU writes it and as DRAM holds it; only cleaned 64-byte lines reach DRAM, and the SMMU walks DRAM;
//   - the SMMU: global pages, the DPU's bank 2 (SCTLR/TTBR0/TCR/TCR2/MAIR/FSR/RESUME, TLBIALL/TLBSYNC/TLBSTATUS), a TLB that only
//     TLBIALL empties, the walk of the bank's registers (SEP other than 7 faults every IOVA with bit 31 set, as on SM8550), faults
//     into FSR/FAR/FSYNR0; and a record of every write (the stream's group, S2CR, CBAR, CBA2R must never be written);
//   - the DPU: pipes with shadow and latched registers, CTL_FLUSH pending until the next frame start, TOP INTR EN/STATUS/CLEAR (the
//     status latches with its enable off), MDSS HW_INTR_STATUS, the INTF1 frame counter, and each frame's fetch of every rect's first
//     and last pixel through the SMMU (a fault is an underrun);
//   - time: a simulated clock with a frame every 8333 us; the vsync interrupt (when live) runs the SPI handler at a frame start.
// The tests: the table layout and its descriptors (stage 1 and 2), the window mapping and its guard, the bank plan for every route
// and bank kind, the in-place enable and its undo (readback refusals, a stuck TLB sync, a fault during the watch), the take-over of
// a bank the boot loader translates, the four ladder steps, the flip service (windows, LRU, TLB invalidation, refusals, the clean
// policy, the alpha bit, multirect), the safety reverts (missed latch, fault, underrun, the watch), the interrupt (service, misses),
// the rate-limited summary.
//   c++ -std=c++20 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer -I.. dpu_flip_host.cpp -o /tmp/dpu_flip_host && /tmp/dpu_flip_host
#include <algorithm>
#include <array>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <functional>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <thread>
#include <vector>
#include "DpuFlip.h"
#include "../../NativeGopDisplay/GopDirectScanout.h"
#include "prepare_model.h"

using namespace pianodpu;
using namespace pianodpu::flip;
namespace sm = pianodpu::smmu;
static int failures;
#define CHECK(c) do { if (!(c)) { std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++failures; } } while (0)

// --------------------------------------------------------------------------------------------------------------- RAM
struct Ram {
  std::vector<uint64_t> cpu, dram;   // the table buffer
  uint64_t pa = 0x8c1000000ull;
  unsigned cleans = 0;
  void alloc(size_t words)
  {
    cpu.assign(words, 0x5a5a5a5a5a5a5a5aull);   // garbage until written
    dram.assign(words, 0xa5a5a5a5a5a5a5a5ull);
  }
  bool contains(uint64_t a) const { return a >= pa && a < pa + dram.size() * 8; }
  void clean(const void *p, size_t n)
  {
    ++cleans;
    const size_t off = size_t(static_cast<const uint8_t *>(p) - reinterpret_cast<const uint8_t *>(cpu.data()));
    const size_t first = off / 64 * 8, last = (off + n + 63) / 64 * 8;
    for (size_t i = first; i < last && i < cpu.size(); ++i) dram[i] = cpu[i];
  }
  uint64_t load64(uint64_t a) const { return contains(a) ? dram[(a - pa) / 8] : 0; }
  bool coherent() const { return cpu == dram; }
};

// The boot loader's own tables (for a bank with translation on): another memory, walked through Load64.
struct BootTables {
  std::map<uint64_t, uint64_t> mem;
  uint64_t load64(uint64_t a) const
  {
    auto it = mem.find(a);
    return it == mem.end() ? 0 : it->second;
  }
};

// -------------------------------------------------------------------------------------------------------------- the SMMU
struct SmmuModel {
  std::map<uint32_t, uint32_t> regs;
  std::vector<std::pair<uint32_t, uint32_t>> writes;
  std::map<uint64_t, uint64_t> tlb;   // 4 KiB IOVA page -> PA page
  Ram *ram = nullptr;
  BootTables *boot = nullptr;
  unsigned pages = 128, bank = 2;
  unsigned syncBusy = 2, syncLeft = 0;
  bool syncStuck = false, ignoreTtbr = false, ignoreSctlrM = false, walkFromLevel0 = false;
  unsigned faultAfter = 0;            // > 0: the n-th translation from now on faults
  unsigned translations = 0;
  uint32_t cb() const { return (pages + bank) * 4096; }
  explicit SmmuModel(uint32_t sctlr = 0xe0)
  {
    regs[0x20] = 0x6000007f;               // S1TS, S2TS, 127 groups
    regs[0x24] = 0x60000053;               // 128 pages, 83 banks
    regs[0x28] = 0x00001055;               // PTFS 4 KiB, OAS 48, IAS 48
    regs[0x800 + 4 * 1] = 0x80000060;      // UFS
    regs[0xc00 + 4 * 1] = 0x00000052;
    regs[0x800 + 4 * 5] = 0x80020800;      // 0x800 mask 2
    regs[0xc00 + 4 * 5] = 0x00000002;      // translate, bank 2
    regs[0x1000 + 4 * 2] = 0x0001f000;     // stage 1, stage 2 bypass
    regs[0x1800 + 4 * 2] = 0x1;            // VA64
    regs[cb()] = sctlr;
    regs[cb() + sm::kTcr] = 0x80000000;    // whatever the boot loader left
    regs[cb() + sm::kTcr2] = 0x00000000;
    regs[cb() + sm::kTtbr0Lo] = 0x12345000;
    regs[cb() + sm::kTtbr0Hi] = 0x00030000;   // ASID 3
    regs[cb() + sm::kMair0] = 0x0000ff44;
  }
  uint32_t rd(uint32_t off)
  {
    if (off == cb() + sm::kTlbStatus) {
      if (syncStuck) return 1;
      if (syncLeft) {
        --syncLeft;
        return 1;
      }
      return 0;
    }
    auto it = regs.find(off);
    return it == regs.end() ? 0 : it->second;
  }
  void wr(uint32_t off, uint32_t v)
  {
    writes.push_back({off, v});
    if (off == cb() + sm::kFsr) {
      regs[off] &= ~v;
      return;
    }
    if (off == cb() + sm::kTlbiAll) {
      tlb.clear();
      return;
    }
    if (off == cb() + sm::kTlbSync) {
      syncLeft = syncBusy;
      return;
    }
    if (off == cb() + sm::kResume) {
      regs[cb() + sm::kFsr] &= ~sm::kFsrSs;
      return;
    }
    if (ignoreTtbr && (off == cb() + sm::kTtbr0Lo || off == cb() + sm::kTtbr0Hi)) return;
    if (ignoreSctlrM && off == cb() + sm::kSctlr) v &= ~1u;
    regs[off] = v;
  }
  bool onlyBankWrites() const
  {
    for (auto &w : writes)
      if (w.first < cb() || w.first >= cb() + 4096) return false;
    return true;
  }
  void fault(uint32_t iova, unsigned level, uint32_t bit)
  {
    uint32_t &fsr = regs[cb() + sm::kFsr];
    if (fsr & sm::kFsrFaults) {   // the first fault's syndrome stays; MULTI says there were more
      fsr |= 1u << 31;
      return;
    }
    fsr |= bit;
    regs[cb() + sm::kFarLo] = iova;
    regs[cb() + sm::kFarHi] = 0;
    regs[cb() + sm::kFsynr0] = level;
  }
  // A DPU read of one IOVA. False: a fault (recorded).
  bool translate(uint32_t iova, uint64_t *pa)
  {
    ++translations;
    if (!(rd(cb()) & 1u)) {
      *pa = iova;
      return true;
    }
    if (faultAfter && !--faultAfter) {
      fault(iova, 3, 1u << 1);
      return false;
    }
    auto hit = tlb.find(iova >> 12);
    if (hit != tlb.end()) {
      *pa = hit->second << 12 | (iova & 0xfffu);
      return true;
    }
    const uint32_t tcr2 = rd(cb() + sm::kTcr2), cbar = rd(0x1000 + 4 * bank);
    if (((cbar >> 16) & 3u) == 1 && ((tcr2 >> 15) & 7u) != 7 && (iova & 0x80000000u)) {   // SEP below bit 31: out of TTBR0's range
      fault(iova, 0, 1u << 1);
      return false;
    }
    SmmuBank b{};
    b.tcr = rd(cb() + sm::kTcr);
    if (walkFromLevel0) b.tcr = (b.tcr & ~0x3fu) | 16;   // as if the walk started at level 0
    b.ttbr0lo = rd(cb() + sm::kTtbr0Lo);
    b.ttbr0hi = rd(cb() + sm::kTtbr0Hi);
    const Walk w = walk(b, iova, [&](uint64_t a) { return ram && ram->contains(a) ? ram->load64(a) : boot ? boot->load64(a) : 0; });
    if (!w.ok) {
      fault(iova, w.level, 1u << 1);
      return false;
    }
    if (!(w.desc[w.loads - 1] & sm::kAf)) {
      fault(iova, w.level, 1u << 2);
      return false;
    }
    tlb[iova >> 12] = w.pa >> 12;
    *pa = w.pa;
    return true;
  }
};

// --------------------------------------------------------------------------------------------------------------- the DPU
struct DpuModel {
  std::map<uint64_t, uint32_t> regs, active;
  std::vector<std::pair<uint64_t, uint32_t>> writes;
  uint32_t pendingFlush = 0, status = 0, en = 0, frameCount = 1000, rightFrameCount = 1000, mdssOther = 0;
  bool latchNever = false, rightStalled = false, rawLatch = true, underrunNext = false;
  uint64_t ignoredWrite = 0;
  unsigned flushWrites = 0;
  SmmuModel *smmu = nullptr;
  std::vector<uint64_t> lastFetch;          // the PAs of the last frame's fetches (first and last pixel of every rect)
  std::vector<uint32_t> fetchIova;
  static constexpr uint64_t kFlush = kMdp + kCtlBase + kCtlFlush;
  uint32_t rd(uint64_t pa)
  {
    if (pa == kFlush) return pendingFlush;
    if (pa == kMdp + kTopIntrStatus) return status;
    if (pa == kMdp + kTopIntrEn) return en;
    if (pa == kMdss + kMdssIntrStatus) return ((status & en) ? kMdssIntrMdp : 0) | mdssOther;
    if (pa == kMdp + kIntfBase + kIntfStride + kIntfFrameCount) return frameCount;
    if (pa == kMdp + kIntfBase + 2 * kIntfStride + kIntfFrameCount) return rightFrameCount;
    auto it = regs.find(pa);
    return it == regs.end() ? 0 : it->second;
  }
  void wr(uint64_t pa, uint32_t v)
  {
    writes.push_back({pa, v});
    if (pa == ignoredWrite) return;
    if (pa == kFlush) {
      pendingFlush |= v;
      ++flushWrites;
      return;
    }
    if (pa == kMdp + kTopIntrClear) {
      status &= ~v;
      return;
    }
    if (pa == kMdp + kTopIntrEn) {
      en = v;
      return;
    }
    regs[pa] = v;
  }
  void latchPipe(unsigned i)
  {
    const uint64_t b = kMdp + kPipes[i].base;
    for (uint32_t off : {kSrc0Addr, kSrc1Addr, kYStride0, kSrcFormat, kSrcFormatRec1, kSrcXy, kSrcXyRec1,
                         kSrcSize, kSrcSizeRec1, kMultirect, kOutSize, kOutXy})
      active[b + off] = rd(b + off);
    if (kPipes[i].vig)
      for (uint32_t off : scaler::kRegisters)
        active[b + off] = rd(b + off);
  }
  uint32_t act(unsigned pipe, uint32_t off) { return active[kMdp + kPipes[pipe].base + off]; }
  void fetch()
  {
    lastFetch.clear();
    fetchIova.clear();
    for (unsigned i = 0; i < kPipeCount; ++i) {
      if (i == overlay::kCursorPipe && !(active[kMdp + kCtlBase + kCtlFetchActive] & overlay::kCursorFetch)) continue;
      if (!act(i, kSrcSize) || !act(i, kSrc0Addr)) continue;
      const bool two = act(i, kMultirect) & 1u;
      for (unsigned r = 0; r < (two ? 2u : 1u); ++r) {
        const uint32_t addr = act(i, r ? kSrc1Addr : kSrc0Addr), xy = act(i, r ? kSrcXyRec1 : kSrcXy),
                       size = act(i, r ? kSrcSizeRec1 : kSrcSize);
        const uint32_t stride = r ? act(i, kYStride0) >> 16 : act(i, kYStride0) & 0xffffu;
        const uint32_t x = xy & 0xffffu, y = xy >> 16, w = size & 0xffffu, h = size >> 16;
        const uint32_t first = addr + y * stride + x * 4, last = addr + (y + h - 1) * stride + (x + w) * 4 - 1;
        for (uint32_t iova : {first, last}) {
          uint64_t pa = 0;
          fetchIova.push_back(iova);
          if (!smmu || smmu->translate(iova, &pa)) lastFetch.push_back(pa);
          else status |= 1u << 26;   // a fetch error: an underrun
        }
      }
    }
  }
  void frame()
  {
    ++frameCount;
    if (!rightStalled) ++rightFrameCount;
    if (pendingFlush && !latchNever) {
      if (pendingFlush & (1u << 17))
        for (uint32_t offset : {kCtlFetchActive, kCtlPipeActive})
          active[kMdp + kCtlBase + offset] = rd(kMdp + kCtlBase + offset);
      for (unsigned i = 0; i < kPipeCount; ++i)
        if ((pendingFlush >> kPipes[i].flushBit) & 1u) latchPipe(i);
      for (unsigned i = 0; i < 2; ++i)
        if (pendingFlush & (1u << kLmFlushBit[i])) {
          const uint64_t lm = kMdp + kLmBase + i * kLmStride;
          for (uint32_t offset : {kLmBgSrcSel, kLmBorder0, kLmBorder1}) active[lm + offset] = rd(lm + offset);
          for (unsigned stage = 0; stage < kLmStages; ++stage) {
            const uint64_t source = lm + lmStage(stage) + kLmFgSrcSel;
            active[source] = rd(source);
          }
        }
      pendingFlush = 0;
    }
    if (rawLatch || (en & (1u << 27))) status |= 1u << 27;
    if (rawLatch || (en & (1u << 29))) status |= 1u << 29;
    fetch();
    if (underrunNext) {
      status |= 1u << 26;
      underrunNext = false;
    }
  }
  std::set<uint64_t> written() const
  {
    std::set<uint64_t> s;
    for (auto &w : writes) s.insert(w.first);
    return s;
  }
};

// The modelled boot-loader state (dpu_host.cpp's): VIG0 left half, VIG1 right half by SRC_XY, 'BGRA' with alpha, CTL0 video on
// INTF1+INTF2, LM0/LM1, DSC, 120 Hz; the clocks on. variant 1: VIG1 by its address (+6400) instead of SRC_XY; 2: one DMA0 pipe,
// multirect, rect 1 at +6400.
static void bootState(DpuModel &d, int variant = 0)
{
  auto set = [&](uint64_t pa, uint32_t v) { d.regs[pa] = v; };
  set(kGcc + kGccDispAhb, 1);
  set(kDispCc + kCcMdssGdsc, 0x80000000);
  set(kDispCc + kCcAhb, 1);
  set(kDispCc + kCcMdp, 1);
  const uint64_t c = kMdp + kCtlBase;
  set(c + kCtlTop, 0xf0000000);
  set(c + kCtlIntfActive, 0x6);
  set(c + kCtlIntfMaster, 0x2);
  set(c + kCtlLayerActive, 0x3);
  set(c + kCtlDscActive, 0x3);
  for (unsigned l = 0; l < kLmCount; ++l)
    for (unsigned st = 0; st < kLmStages; ++st) set(kMdp + kLmBase + kLmStride * l + lmStage(st) + kLmFgSrcSel, 0xc0c0);
  if (variant == 2) {
    const uint64_t b = kMdp + kPipes[4].base;   // DMA0
    set(b + kSrcSize, 2136u << 16 | 1600);
    set(b + kSrcSizeRec1, 2136u << 16 | 1600);
    set(b + kOutSize, 2136u << 16 | 1600);
    set(b + kSrc0Addr, uint32_t(kSplash));
    set(b + kSrc1Addr, uint32_t(kSplash) + 6400);
    set(b + kYStride0, kSplashStride << 16 | kSplashStride);
    set(b + kSrcFormat, 0x000236ff);
    set(b + kSrcFormatRec1, 0x000236ff);
    set(b + kUnpack, 0x03020001);
    set(b + kUnpackRec1, 0x03020001);
    set(b + kMultirect, 1);
    set(c + kCtlPipeActive, 1u << 0);
    set(c + kCtlFetchActive, 1u << 0);
    set(kMdp + kLmBase + lmStage(0) + kLmFgSrcSel, 0xc000);                 // DMA0 rect 0
    set(kMdp + kLmBase + kLmStride + lmStage(0) + kLmFgSrcSel, 0xc010);     // DMA0 rect 1
  } else {
    for (unsigned v = 0; v < 2; ++v) {
      const uint64_t b = kMdp + kPipes[v].base;
      set(b + kSrcSize, 2136u << 16 | 1600);
      set(b + kOutSize, 2136u << 16 | 1600);
      set(b + kSrcXy, v && variant == 0 ? 1600 : 0);
      set(b + kSrc0Addr, uint32_t(kSplash) + (v && variant == 1 ? 6400 : 0));
      set(b + kYStride0, kSplashStride);
      set(b + kSrcFormat, 0x000237ff);
      set(b + kUnpack, 0x03020001);
    }
    set(c + kCtlPipeActive, 1u << 16 | 1u << 17);
    set(c + kCtlFetchActive, 1u << 16 | 1u << 17);
    set(kMdp + kLmBase + lmStage(0) + kLmFgSrcSel, 0xc040);
    set(kMdp + kLmBase + kLmStride + lmStage(0) + kLmFgSrcSel, 0xc041);
  }
  set(kMdp + kLmBase + kLmOutSize, 2136u << 16 | 1600);
  set(kMdp + kLmBase + kLmStride + kLmOutSize, 2136u << 16 | 1600);
  set(kMdp + kLmBase + kLmStride + kLmOpMode, 0x80000000);
  for (unsigned i = 1; i <= 2; ++i) {
    const uint64_t b = kMdp + kIntfBase + kIntfStride * i;
    const unsigned htotal = 576, vtotal = 2310;
    set(b + kIntfEn, 1);
    set(b + kIntfHsyncCtl, htotal << 16 | 16);
    set(b + kIntfVsyncPeriod, vtotal * htotal);
    set(b + kIntfVsyncWidth, 2 * htotal);
    set(b + kIntfDispVStart, 106 * htotal);
    set(b + kIntfDispVEnd, (vtotal - 68) * htotal - 1);
    set(b + kIntfDispHctl, (htotal - 117 - 1) << 16 | 32);
    set(b + kIntfConfig2, 0x1011);
    set(b + kIntfCountEn, 3);
  }
  for (unsigned i = 0; i < kPipeCount; ++i) d.latchPipe(i);
}

// ----------------------------------------------------------------------------------------------------------- the surfaces
struct FakeLease {
  bool effective = true;
  unsigned references = 0, drops = 0;
};
struct FakeSurface {
  std::vector<uint64_t> pages;   // 4 KiB pages of its memory
  uint64_t length = 0;
  int refs = 0;
  FakeLease lease;
  bool cleanable = true, mapFails = false;
  uint32_t cacheMode = 0;
  unsigned cleans = 0;
  uint32_t seed = 1;
  PrepareModel md;   // its memory descriptor's prepares (XNU's read-only rule)
  // 16 KiB pages from base, every fourth 16 KiB page skipped (not contiguous)
  FakeSurface(uint64_t base, uint64_t bytes)
  {
    length = bytes;
    uint64_t pa = base;
    for (uint64_t off = 0; off < bytes; off += 4096) {
      pages.push_back(pa);
      pa += 4096;
      if ((off / 4096) % 4 == 3) pa += 16384 * ((off / 16384) % 4 == 3 ? 1 : 0);
    }
  }
};
struct Cookie {
  FakeSurface *s;
  bool prepared;
  FakeLease *lease = nullptr;
};

// ---------------------------------------------------------------------------------------------------------- the Hw model
struct HostHw {
  DpuModel &dpu;
  SmmuModel &smmu;
  Ram &ram;
  uint64_t now = 0, nextFrame = 8333;
  uint32_t frameUs = 8333, extraLatchSleepUs = 0;
  std::vector<uint32_t> latchSleeps;
  std::function<void()> beforeFrame{};
  bool irq = true, deliver = true, irqDead = false;
  unsigned misses = 0, handled = 0, strays = 0;
  uint32_t gen = 0, armed = 0, sticky = 0;
  std::vector<std::string> notes;
  bool verbose = false, allocFails = false;
  FakeSurface testBuf{0x900000000ull, 2136ull * 12800};
  FakeSurface testGlyph{kXnuDramBase + 0x8000000, 65536};
  int liveCookies = 0;
  unsigned readOnlyPrepares = 0;
  pianodisplay::Fence producer{2, (1ull << 63) | (1ull << 32), 0, 42, 42};
  uint64_t nonWcPage = 0, failCleanBytes = 0;
  std::vector<std::string> cleanEvents;
  bool traceClean = false;
  bool sharedSmmu = false;
  unsigned leafInvalidations = 0;
  HostHw(DpuModel &d, SmmuModel &s, Ram &r) : dpu(d), smmu(s), ram(r) {}

  uint32_t rd(uint64_t pa) { return dpu.rd(pa); }
  void wr(uint64_t pa, uint32_t v)
  {
    if (traceClean && v && pa == DpuModel::kFlush) cleanEvents.emplace_back("flush");
    dpu.wr(pa, v);
  }
  void barrier() { if (traceClean) cleanEvents.emplace_back("barrier"); }
  uint32_t smmuRd(uint32_t off) { return smmu.rd(off); }
  void smmuWr(uint32_t off, uint32_t v) { smmu.wr(off, v); }
  void smmuWr64(uint32_t off, uint64_t value)
  {
    const uint64_t page = value & ((1ull << 44) - 1);
    CHECK(sharedSmmu && off == smmu.cb() + sm::kTlbival && (value >> 48) == 3);
    CHECK(page >= (sm::kWindowBase >> 12) && page < (sm::windowIova(sm::kSlots + sm::kCursorSlots) >> 12));
    smmu.tlb.erase(page);
    ++leafInvalidations;
  }
  uint64_t nowUs() { return now; }
  void tick()   // one frame start: the DPU, then the interrupt when live
  {
    if (beforeFrame) beforeFrame();
    now = nextFrame;
    nextFrame += frameUs;
    dpu.frame();
    if (irqLive() && deliver && (dpu.rd(kMdss + kMdssIntrStatus) & kMdssIntrMdp)) {
      const uint32_t bits = serviceIrq([&](uint64_t pa) { return dpu.rd(pa); }, [&](uint64_t pa, uint32_t v) { dpu.wr(pa, v); });
      if (bits) {
        sticky |= bits;
        ++handled;
        ++gen;
      } else {
        ++strays;
      }
    }
  }
  void advance(uint64_t us)
  {
    const uint64_t target = now + us;
    while (nextFrame <= target) tick();
    now = target;
  }
  void delayUs(uint32_t us) { advance(us); }
  void sleepMs(uint32_t ms) { advance(uint64_t(ms) * 1000); }
  void sleepLatchPollUs(uint32_t us)
  {
    latchSleeps.push_back(us);
    advance(us + extraLatchSleepUs);
    extraLatchSleepUs = 0;
  }
  void vsyncArm() { armed = gen; }
  bool waitVsync(uint32_t us)
  {
    if (!irqLive()) {
      advance((us < 1000 ? us : 1000) + extraLatchSleepUs);
      extraLatchSleepUs = 0;
      return false;
    }
    const uint64_t target = now + us;
    while (nextFrame <= target) {
      tick();
      if (gen != armed) {
        armed = gen;
        return true;
      }
    }
    now = target;
    return false;
  }
  bool attached = false;
  void attachIrq() { attached = irq; }
  bool irqLive() const { return attached && !irqDead; }
  uint32_t clientVsync() const { return 0; }   // no PianoDpuVblank client in the model (K11 #6)
  void irqMiss()
  {
    if (++misses >= 3) irqDead = true;
  }
  void irqDelivered() { misses = 0; }
  uint64_t irqCount() const { return handled + strays; }
  uint32_t takeIrqBits()
  {
    const uint32_t b = sticky;
    sticky = 0;
    return b;
  }
  void clean(const void *p, size_t n) { ram.clean(p, n); }
  bool allocTables(uint64_t **cpu, uint64_t *pa)
  {
    if (allocFails) return false;
    ram.alloc(size_t(sm::kTablePages) * 512);
    *cpu = ram.cpu.data();
    *pa = ram.pa;
    return true;
  }
  bool allocGuard(uint64_t *pa)
  {
    *pa = 0x8c2000000ull;
    return true;
  }
  uint64_t surfaceLength(const PianoDpuFlipRequest &r) { return static_cast<FakeSurface *>(r.surface)->length; }
  unsigned backingChecks = 0, failBackingCheck = 0;
  bool surfaceBackingCurrent(const PianoDpuFlipRequest &) { return ++backingChecks != failBackingCheck; }
  bool surfaceMap(const PianoDpuFlipRequest &r, uint64_t *pages, unsigned max, unsigned *count, void **cookie, const char **why,
                  void *lease = nullptr, bool = false)
  {
    FakeSurface *f = static_cast<FakeSurface *>(r.surface);
    if (f->mapFails || f->pages.size() > max) {
      *why = "the model refuses";
      return false;
    }
    const PianoPrepared how = f->md.prepareShared();   // as DpuFlip.cpp's KernelHw::surfaceMap
    if (how == pianoPrepareNone) {
      *why = "prepare failed";
      return false;
    }
    if (how == pianoPrepareReadOnly) ++readOnlyPrepares;
    for (size_t i = 0; i < f->pages.size(); ++i) pages[i] = f->pages[i];
    *count = unsigned(f->pages.size());
    auto *producer = static_cast<FakeLease *>(lease);
    if (producer) ++producer->references;
    *cookie = new Cookie{f, true, producer};
    ++f->refs;
    ++liveCookies;
    return true;
  }
  bool surfaceClean(void *cookie, uint64_t, uint64_t)
  {
    FakeSurface *f = static_cast<Cookie *>(cookie)->s;
    ++f->cleans;
    return f->cleanable;
  }
  uint32_t surfaceCacheMode(void *cookie) { return static_cast<Cookie *>(cookie)->s->cacheMode; }
  CleanPages surfaceAttributes(const uint64_t *pages, unsigned count)
  {
    if (traceClean) cleanEvents.emplace_back("check");
    advance(10);
    return cachePages(count, [&](unsigned i) { return pages[i] & sm::kOutMask; },
                      [&](uint64_t pa, unsigned &attr) { attr = pa == nonWcPage ? 0 : 1; return true; }, 1, 1);
  }
  bool surfaceCleanPhysical(const uint64_t *, uint64_t, uint64_t bytes)
  {
    if (traceClean) cleanEvents.emplace_back("clean");
    advance(100);
    barrier();
    return failCleanBytes != bytes && failCleanBytes != UINT64_MAX;
  }
  bool surfaceDirectClean(const uint64_t *ptes, unsigned, uint64_t bytes, uint64_t offset = 0)
  {
    return surfaceCleanPhysical(ptes, offset, bytes);
  }
  bool surfaceDirectProducer(const PianoDpuDirectRequest &r)
  {
    const auto *lease = static_cast<const FakeLease *>(r.lease);
    return lease && lease->effective && producer.covers(r.producer);
  }
  bool surfaceDirectCurrent(const PianoDpuFlipRequest &r, uint32_t seed)
  {
    const auto *surface = static_cast<FakeSurface *>(r.surface);
    return surface && r.memory == &surface->length && seed == surface->seed;
  }
  void surfaceRelease(void *cookie)
  {
    Cookie *c = static_cast<Cookie *>(cookie);
    if (c->prepared) c->s->md.complete();
    --c->s->refs;
    if (c->lease) {
      CHECK(c->lease->references);
      --c->lease->references;
      ++c->lease->drops;
    }
    --liveCookies;
    delete c;
  }
  bool testBuffer(uint64_t *pages, unsigned max, unsigned *count, void **cookie, bool cursor = false)
  {
    auto &buffer = cursor ? testGlyph : testBuf;
    if (buffer.pages.size() > max) return false;
    for (size_t i = 0; i < buffer.pages.size(); ++i) pages[i] = buffer.pages[i];
    *count = unsigned(buffer.pages.size());
    *cookie = new Cookie{&buffer, false};
    ++buffer.refs;
    ++liveCookies;
    return true;
  }
  void note(const char *fmt, ...) __attribute__((format(printf, 2, 3)))
  {
    char line[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    notes.push_back(line);
    if (verbose) std::printf("PianoDpu: %s\n", line);
  }
  bool said(const char *needle) const
  {
    for (auto &n : notes)
      if (n.find(needle) != std::string::npos) return true;
    return false;
  }
};

// One whole rig: models, the survey of them, the engine.
struct Rig {
  Ram ram;
  SmmuModel smmu;
  DpuModel dpu;
  HostHw hw{dpu, smmu, ram};
  Survey s;
  SmmuSurvey m;
  Flipper<HostHw> f{hw};
  std::vector<uint64_t> pageList = std::vector<uint64_t>(sm::kSlotPages);
  explicit Rig(int variant = 0, uint32_t sctlr = 0xe0) : smmu(sctlr)
  {
    f.pages = pageList.data();
    smmu.ram = &ram;
    dpu.smmu = &smmu;
    bootState(dpu, variant);
    survey(s, [&](uint64_t pa) { return dpu.rd(pa); });
    m = surveySmmu(2, [&](uint32_t off) { return smmu.rd(off); });
    smmu.writes.clear();
    dpu.writes.clear();
    f.cfg.holdMs = 100;
    f.cfg.minuteMs = 1000;
  }
  bool ready(bool identity = false)
  {
    f.cfg.level = 4;
    return f.ladder(s, m, identity) && f.state == State::ready;
  }
};

static PianoDpuFlipRequest req(FakeSurface *surface, uint64_t row = 12800, uint32_t format = kFourccBgra)
{
  PianoDpuFlipRequest r{};
  r.size = sizeof r;
  r.version = kPianoDpuFlipVersion;
  r.surface = surface;
  r.memory = surface ? &surface->length : nullptr;   // any stable pointer per surface
  r.rowBytes = row;
  r.width = 3200;
  r.height = 2136;
  r.format = format;
  r.copyUs = 39000;
  return r;
}

// ----------------------------------------------------------------------------------------------------------------- tests
static void testTables()
{
  for (sm::Stage stage : {sm::Stage::s1, sm::Stage::s2}) {
    Ram ram;
    ram.alloc(size_t(sm::kTablePages) * 512);
    sm::Tables t;
    t.cpu = ram.cpu.data();
    t.pa = ram.pa;
    t.stage = stage;
    sm::buildTables(t, [&](const void *p, size_t n) { ram.clean(p, n); });
    CHECK(ram.coherent());
    Walk w = sm::lookup(t, uint32_t(kSplash) + 0x1234);
    CHECK(w.ok && w.pa == kSplash + 0x1234 && w.level == 1);
    CHECK(sm::lookup(t, 0x80000000u).ok && sm::lookup(t, 0x80000000u).pa == 0x80000000u);
    CHECK(sm::lookup(t, 0xffffffffu).ok && sm::lookup(t, 0xffffffffu).pa == 0xffffffffu);
    CHECK(!sm::lookup(t, 0x1000).ok);                     // nothing below the windows
    CHECK(!sm::lookup(t, sm::kWindowBase).ok);            // windows empty
    CHECK(!sm::lookup(t, 0x40000000).ok);                 // 1-2 GiB unmapped
    const uint64_t l1_3 = t.page(sm::kL1Page)[3];
    CHECK((l1_3 & sm::kAf) && sm::descWritable(stage, l1_3) && (l1_3 & 3u) == 1u && (l1_3 & sm::kXn));
    if (stage == sm::Stage::s1) CHECK(((l1_3 >> 2) & 7u) == 0 && ((l1_3 >> 6) & 3u) == 1);   // AttrIndx 0, AP 01
    else CHECK(((l1_3 >> 2) & 0xfu) == 5 && ((l1_3 >> 6) & 3u) == 3);                    // MemAttr NC, S2AP RW
    // A surface in slot 1: 16 KiB pages, not contiguous.
    FakeSurface a(0x8d0000000ull, 2136ull * 12800);
    const char *why = nullptr;
    CHECK(sm::mapSlot(t, 1, a.pages.data(), unsigned(a.pages.size()), 0x8c2000000ull, [&](const void *p, size_t n) { ram.clean(p, n); }, &why));
    CHECK(ram.coherent());
    bool all = true;
    for (size_t i = 0; i < a.pages.size(); i += 97) {
      const Walk p = sm::lookup(t, sm::slotIova(1) + uint32_t(i) * 4096 + 8);
      all &= p.ok && p.pa == a.pages[i] + 8 && p.level == 3 && !sm::descWritable(stage, p.desc[2]);
    }
    CHECK(all);
    const uint32_t end = sm::slotIova(1) + uint32_t(a.pages.size()) * 4096;
    CHECK(sm::lookup(t, end).ok && sm::lookup(t, end).pa == 0x8c2000000ull);                       // the guard
    CHECK(sm::lookup(t, end + 3 * 4096).ok && sm::lookup(t, end + 3 * 4096).pa == 0x8c2003000ull);
    CHECK(!sm::lookup(t, end + 4 * 4096).ok);
    CHECK(!sm::lookup(t, sm::slotIova(0)).ok && !sm::lookup(t, sm::slotIova(2)).ok);
    // A table write without a clean is not seen by the walker's memory.
    t.slotL3(2)[0] = sm::pageDesc(stage, 0x8d0000000ull, false);
    CHECK(!ram.coherent());
    ram.clean(t.slotL3(2), 8);
    sm::unmapSlot(t, 1, [&](const void *p, size_t n) { ram.clean(p, n); });
    sm::unmapSlot(t, 2, [&](const void *p, size_t n) { ram.clean(p, n); });
    CHECK(ram.coherent() && !sm::lookup(t, sm::slotIova(1)).ok);
    // Refusals: outside XNU's RAM, unaligned, too many, a bad guard.
    uint64_t bad[2] = {0x80000000ull, 0x8d0000000ull};
    CHECK(!sm::mapSlot(t, 0, bad, 2, 0x8c2000000ull, [&](const void *, size_t) {}, &why));
    bad[0] = 0x8d0000800ull;
    CHECK(!sm::mapSlot(t, 0, bad, 2, 0x8c2000000ull, [&](const void *, size_t) {}, &why));
    std::vector<uint64_t> many(sm::kSlotPages, 0x8d0000000ull);
    CHECK(!sm::mapSlot(t, 0, many.data(), sm::kSlotPages - sm::kGuardPages + 1, 0x8c2000000ull, [&](const void *, size_t) {}, &why));
    CHECK(sm::mapSlot(t, 0, many.data(), sm::kSlotPages - sm::kGuardPages, 0x8c2000000ull, [&](const void *, size_t) {}, &why));
    CHECK(!sm::mapSlot(t, 0, many.data(), 4, 0x8c2001000ull, [&](const void *, size_t) {}, &why));
    CHECK(!sm::mapSlot(t, sm::kSlots + sm::kCursorSlots, many.data(), 4, 0x8c2000000ull, [&](const void *, size_t) {}, &why));
    for (unsigned slot = sm::kSlots; slot < sm::kSlots + sm::kCursorSlots; ++slot) {
      CHECK(sm::mapSlot(t, slot, many.data(), 16, 0x8c2000000ull, [&](const void *p, size_t n) { ram.clean(p, n); }, &why));
      const uint32_t iova = sm::windowIova(slot);
      const auto glyph = sm::lookup(t, iova);
      CHECK(glyph.ok && glyph.pa == many.front() && !sm::descWritable(stage, glyph.desc[2]));
      CHECK(sm::lookup(t, iova + 19 * 4096).pa == 0x8c2003000ull && !sm::lookup(t, iova + 20 * 4096).ok);
    }
    sm::unmapSlot(t, sm::kSlots, [&](const void *p, size_t n) { ram.clean(p, n); });
    CHECK(!sm::lookup(t, sm::windowIova(sm::kSlots)).ok && sm::lookup(t, sm::windowIova(sm::kSlots + 1)).ok);
  }
  CHECK(sm::kTablePages == 67 && sm::slotIova(3) == 0x16000000u && sm::kSlotPages == 8192);
  CHECK(sm::kTcrS1 == 0x00800020u && sm::tcr2S1(5) == 0x00038005u && sm::tcrS2(5) == 0x00050060u);
}

static void testSlotClockWrap()
{
  sm::Slots windows;
  int keys[sm::kSlots] = {};
  windows.clock = UINT64_MAX - 2;
  for (unsigned i = 0; i < sm::kSlots; ++i)
    windows.take(i, &keys[i], &keys[i], nullptr, 1);
  windows.shown = 3;
  windows.pending = 1;
  CHECK(windows.clock == 1 && windows.victim() == 0);
  CHECK(windows.find(&keys[0], &keys[0]) == 0 && windows.victim() == 2);
}

static void testPlan()
{
  {   // the expected case: bank off, stage 1, VA64
    SmmuModel smmu(0xe0);
    const SmmuSurvey m = surveySmmu(2, [&](uint32_t off) { return smmu.rd(off); });
    const sm::BankPlan p = sm::planBank(m, smmu.rd(0x20), smmu.rd(0x28), false);
    CHECK(p.ok && p.route == Route::bankOff && p.stage == sm::Stage::s1 && p.bank == 2 && p.group == 5 && p.cb == (128 + 2) * 4096u);
    CHECK(p.pasize == 5);
    CHECK(!sm::planBank(m, smmu.rd(0x20), 0x00001005, false).ok);            // OAS 32 bits
    CHECK(sm::planBank(m, smmu.rd(0x20), 0x00001015, false).pasize == 1);    // OAS 36 bits: XNU's RAM ends at 48 GiB
    CHECK(sm::planBank(m, smmu.rd(0x20), 0x00001025, false).pasize == 2);    // OAS 40 bits
    CHECK(sm::planBank(m, smmu.rd(0x20), 0x00001075, false).pasize == 5);    // above 48: 48
    CHECK(!sm::planBank(m, smmu.rd(0x20), 0x00000055, false).ok);            // no 4 KiB AArch64 tables
    CHECK(!sm::planBank(m, 0x2000007f, smmu.rd(0x28), false).ok);            // no stage 1
    const sm::BankRegs found{0xe0, 0, 0x12345000, 0x00030000, 0x80000000, 0xff44, 0};
    const sm::BankRegs w = sm::wantRegs(p, found, 0x8c1000000ull);
    CHECK(w.ttbr0lo == 0xc1000000u && w.ttbr0hi == 0x00030008u && w.tcr == 0x00800020u && w.tcr2 == 0x00038005u && w.mair0 == 0x44);
    CHECK(w.sctlr == 0x61);   // 0xe0 without CFCFG, with M, CFRE, CFIE: sheng's 0x61
  }
  {   // translation on: only with the boot loader's tables verified
    SmmuModel smmu(0x1e5);
    const SmmuSurvey m = surveySmmu(2, [&](uint32_t off) { return smmu.rd(off); });
    CHECK(!sm::planBank(m, smmu.rd(0x20), smmu.rd(0x28), false).ok);
    const sm::BankPlan p = sm::planBank(m, smmu.rd(0x20), smmu.rd(0x28), true);
    CHECK(p.ok && p.route == Route::bankOn);
    CHECK(sm::wantRegs(p, sm::BankRegs{0x1e5, 0, 0, 0, 0, 0, 0}, 0x8c1000000ull).sctlr == 0x165);   // CFCFG off, M CFRE CFIE on
  }
  {   // bypass, none, fault, level 1: refused
    SmmuModel smmu(0);
    smmu.regs[0xc00 + 4 * 5] = 0x00010000;
    SmmuSurvey m = surveySmmu(2, [&](uint32_t off) { return smmu.rd(off); });
    CHECK(!sm::planBank(m, smmu.rd(0x20), smmu.rd(0x28), true).ok);
    smmu.regs[0x800 + 4 * 5] = 0;
    m = surveySmmu(2, [&](uint32_t off) { return smmu.rd(off); });
    CHECK(!sm::planBank(m, smmu.rd(0x20), smmu.rd(0x28), true).ok);
    SmmuModel s1(0xe0);
    m = surveySmmu(1, [&](uint32_t off) { return s1.rd(off); });
    CHECK(!sm::planBank(m, s1.rd(0x20), s1.rd(0x28), true).ok);
  }
  {   // stage 2 alone, off: ours, the stage 2 format; stage 2 on, nested, stage-2-fault and AArch32 banks: refused
    SmmuModel smmu(0);
    smmu.regs[0x1000 + 4 * 2] = 0x00000005;   // type 0, VMID 5
    SmmuSurvey m = surveySmmu(2, [&](uint32_t off) { return smmu.rd(off); });
    sm::BankPlan p = sm::planBank(m, smmu.rd(0x20), smmu.rd(0x28), false);
    CHECK(p.ok && p.stage == sm::Stage::s2 && route(m) == Route::other);
    CHECK(sm::wantRegs(p, sm::BankRegs{}, 0x8c1000000ull).tcr == 0x00050060u);
    smmu.regs[smmu.cb()] = 1;
    m = surveySmmu(2, [&](uint32_t off) { return smmu.rd(off); });
    CHECK(!sm::planBank(m, smmu.rd(0x20), smmu.rd(0x28), true).ok);
    smmu.regs[smmu.cb()] = 0;
    for (uint32_t type : {2u, 3u}) {
      smmu.regs[0x1000 + 4 * 2] = type << 16;
      m = surveySmmu(2, [&](uint32_t off) { return smmu.rd(off); });
      CHECK(!sm::planBank(m, smmu.rd(0x20), smmu.rd(0x28), true).ok);
    }
    smmu.regs[0x1000 + 4 * 2] = 0x0001f000;
    smmu.regs[0x1800 + 4 * 2] = 0;
    m = surveySmmu(2, [&](uint32_t off) { return smmu.rd(off); });
    CHECK(!sm::planBank(m, smmu.rd(0x20), smmu.rd(0x28), false).ok);
  }
}

struct Io {
  SmmuModel &m;
  HostHw *hw = nullptr;
  uint32_t rd(uint32_t off) { return m.rd(off); }
  void wr(uint32_t off, uint32_t v) { m.wr(off, v); }
  void delayUs(uint32_t us)
  {
    if (hw) hw->advance(us);
  }
};

static void testEnable()
{
  {   // the expected case, with the display fetching the splash through the new table every frame of the watch
    Rig r;
    Io io{r.smmu, &r.hw};
    const sm::BankPlan p = sm::planBank(r.m, r.smmu.rd(0x20), r.smmu.rd(0x28), false);
    uint64_t *cpu = nullptr, pa = 0;
    r.hw.allocTables(&cpu, &pa);
    sm::Tables t{cpu, pa, p.stage};
    sm::buildTables(t, [&](const void *q, size_t n) { r.ram.clean(q, n); });
    const sm::BankRegs found = sm::readBank(io, p.cb);
    const unsigned before = r.smmu.translations;
    const sm::EnableResult e = sm::enableBank(p, found, pa, 50000, io);
    CHECK(e.ok && e.watchedUs == 50000 && e.fsr == 0);
    CHECK(r.smmu.translations > before + 20);              // 6 frames x 4 fetches, all identity
    CHECK(r.dpu.lastFetch.size() == 4 && r.dpu.lastFetch[0] == kSplash && !(r.dpu.status & (1u << 26)));
    CHECK(r.smmu.onlyBankWrites());                        // the route is never written
    // Order: TTBR0 first, SCTLR (M) last; the TLB synced before M.
    size_t ttbr = 99, sync = 99, sctlr = 99;
    for (size_t i = 0; i < r.smmu.writes.size(); ++i) {
      const uint32_t off = r.smmu.writes[i].first - p.cb;
      if (off == sm::kTtbr0Lo && ttbr == 99) ttbr = i;
      if (off == sm::kTlbSync) sync = i;
      if (off == sm::kSctlr) sctlr = i;
    }
    CHECK(ttbr < sync && sync < sctlr && sctlr == r.smmu.writes.size() - 1);
    for (auto &w : r.smmu.writes)   // the TLB operations' ignored values are never 0; MAIR1 is not written
      CHECK((w.second != 0 || (w.first - p.cb != sm::kTlbiAll && w.first - p.cb != sm::kTlbSync)) && w.first - p.cb != sm::kMair1);
    CHECK(r.smmu.rd(p.cb) == 0x61 && r.smmu.rd(p.cb + sm::kTcr2) == 0x38005 && r.smmu.rd(p.cb + sm::kMair0) == 0x44);
    // Back as found.
    CHECK(sm::restoreBank(p, found, io));
    const sm::BankRegs now = sm::readBank(io, p.cb);
    CHECK(now.sctlr == found.sctlr && now.ttbr0lo == found.ttbr0lo && now.ttbr0hi == found.ttbr0hi && now.tcr == found.tcr &&
          now.tcr2 == found.tcr2 && now.mair0 == found.mair0);
  }
  {   // the bank ignores TTBR0: refused, as found
    Rig r;
    r.smmu.ignoreTtbr = true;
    Io io{r.smmu, &r.hw};
    const sm::BankPlan p = sm::planBank(r.m, r.smmu.rd(0x20), r.smmu.rd(0x28), false);
    const sm::BankRegs found = sm::readBank(io, p.cb);
    const sm::EnableResult e = sm::enableBank(p, found, 0x8c1000000ull, 50000, io);
    CHECK(!e.ok && std::strstr(e.why, "ignores") && e.restored);
    CHECK(r.smmu.rd(p.cb) == 0xe0 && r.smmu.rd(p.cb + sm::kTcr) == found.tcr);
  }
  {   // a stuck TLB sync: refused before M, as found
    Rig r;
    r.smmu.syncStuck = true;
    Io io{r.smmu, nullptr};
    const sm::BankPlan p = sm::planBank(r.m, r.smmu.rd(0x20), r.smmu.rd(0x28), false);
    const sm::BankRegs found = sm::readBank(io, p.cb);
    const sm::EnableResult e = sm::enableBank(p, found, 0x8c1000000ull, 50000, io);
    CHECK(!e.ok && std::strstr(e.why, "TLB") && !(r.smmu.rd(p.cb) & 1u));
  }
  {   // M does not stick: refused, SCTLR exactly as found
    Rig r;
    r.smmu.ignoreSctlrM = true;
    Io io{r.smmu, &r.hw};
    const sm::BankPlan p = sm::planBank(r.m, r.smmu.rd(0x20), r.smmu.rd(0x28), false);
    const sm::BankRegs found = sm::readBank(io, p.cb);
    const sm::EnableResult e = sm::enableBank(p, found, 0x8c1000000ull, 50000, io);
    CHECK(!e.ok && e.restored && r.smmu.rd(p.cb) == 0xe0);
  }
  {   // the walk starts at level 0 (what SM8550 seemed to do with SEP 0): the splash faults, the watch catches it, undone
    Rig r;
    r.smmu.walkFromLevel0 = true;
    Io io{r.smmu, &r.hw};
    const sm::BankPlan p = sm::planBank(r.m, r.smmu.rd(0x20), r.smmu.rd(0x28), false);
    uint64_t *cpu = nullptr, pa = 0;
    r.hw.allocTables(&cpu, &pa);
    sm::Tables t{cpu, pa, p.stage};
    sm::buildTables(t, [&](const void *q, size_t n) { r.ram.clean(q, n); });
    const sm::BankRegs found = sm::readBank(io, p.cb);
    const sm::EnableResult e = sm::enableBank(p, found, pa, 50000, io);
    CHECK(!e.ok && (e.fsr & 2u) && e.farLo == uint32_t(kSplash) && e.watchedUs < 10000 && e.restored);
    CHECK(r.smmu.rd(p.cb) == 0xe0 && !(r.smmu.rd(p.cb + sm::kFsr) & sm::kFsrFaults));
    r.dpu.status = 0;
    r.hw.advance(9000);
    CHECK(!(r.dpu.status & (1u << 26)) && r.dpu.lastFetch[0] == kSplash);   // the bank off again: the splash fetched as before
  }
}

static void testBankOn()
{
  // The boot loader's table at 0x9e000000: 1 GiB identity blocks for 2-4 GiB (SunUEFI's "translation on?" case).
  BootTables boot;
  boot.mem[0x9e000000 + 8 * 2] = 0x80000000ull | 0x401;
  boot.mem[0x9e000000 + 8 * 3] = 0xc0000000ull | 0x401;
  Rig r(0, 0x1e5);
  r.smmu.boot = &boot;
  r.smmu.regs[r.smmu.cb() + sm::kTcr] = 32;
  r.smmu.regs[r.smmu.cb() + sm::kTcr2] = 0x38005;
  r.smmu.regs[r.smmu.cb() + sm::kTtbr0Lo] = 0x9e000000;
  r.smmu.regs[r.smmu.cb() + sm::kTtbr0Hi] = 0x00050000;
  r.m = surveySmmu(2, [&](uint32_t off) { return r.smmu.rd(off); });
  r.hw.advance(9000);
  CHECK(r.dpu.lastFetch.size() == 4 && r.dpu.lastFetch[0] == kSplash);
  unsigned walks = 0;
  uint64_t bad = 0;
  CHECK(splashIdentity(r.m.found[0].bank, [&](uint64_t a) { return boot.load64(a); }, &walks, &bad) && walks == 23);
  BootTables shifted = boot;
  shifted.mem[0x9e000000 + 8 * 3] = 0x880000000ull | 0x401;   // the splash elsewhere: not identity
  CHECK(!splashIdentity(r.m.found[0].bank, [&](uint64_t a) { return shifted.load64(a); }, &walks, &bad) && bad == kSplash);
  CHECK(!r.ready(false) && r.hw.said("walk them first"));
  Rig q(0, 0x1e5);
  q.smmu.boot = &boot;
  q.smmu.regs[q.smmu.cb() + sm::kTcr] = 32;
  q.smmu.regs[q.smmu.cb() + sm::kTcr2] = 0x38005;
  q.smmu.regs[q.smmu.cb() + sm::kTtbr0Lo] = 0x9e000000;
  q.smmu.regs[q.smmu.cb() + sm::kTtbr0Hi] = 0x00050000;
  q.m = surveySmmu(2, [&](uint32_t off) { return q.smmu.rd(off); });
  CHECK(q.ready(true));
  CHECK(q.smmu.writes.size() > 3 && q.smmu.writes[0].first == q.smmu.cb() && q.smmu.writes[0].second == (0x1e5u & ~1u));   // off first
  CHECK(q.smmu.rd(q.smmu.cb() + sm::kTtbr0Lo) == uint32_t(q.ram.pa) && (q.smmu.rd(q.smmu.cb() + sm::kTtbr0Hi) >> 16) == 5);   // ASID kept
  CHECK(q.f.smmuStop("test") && q.smmu.rd(q.smmu.cb()) == 0x1e5 && q.smmu.rd(q.smmu.cb() + sm::kTtbr0Lo) == 0x9e000000);
  q.hw.advance(9000);
  CHECK(q.dpu.lastFetch[0] == kSplash && q.smmu.onlyBankWrites());
}

static void testLadder()
{
  {   // step 1: three reflushes, interrupt
    Rig r;
    r.f.cfg.level = 1;
    CHECK(r.f.ladder(r.s, r.m, false));
    CHECK(r.hw.said("flip 1: reflush 3/3") && r.hw.said("B1b step 1 passed") && r.hw.handled >= 3 && r.hw.strays == 0);
    CHECK(r.f.state == State::off && r.dpu.flushWrites == 3 && r.smmu.writes.empty());
    // Only the pipes' address/stride/format, the CTL flush and the interrupt enable/clear were written, all pipe values as found.
    std::set<uint64_t> allowed = {DpuModel::kFlush, kMdp + kTopIntrEn, kMdp + kTopIntrClear};
    for (unsigned v = 0; v < 2; ++v)
      for (uint32_t off : {kSrc0Addr, kYStride0, kSrcFormat}) allowed.insert(kMdp + kPipes[v].base + off);
    bool ok = true;
    for (auto &w : r.dpu.writes) {
      ok &= allowed.count(w.first) != 0;
      if (w.first == kMdp + kPipes[0].base + kSrc0Addr || w.first == kMdp + kPipes[1].base + kSrc0Addr) ok &= w.second == uint32_t(kSplash);
      if (w.first == kMdp + kPipes[1].base + kYStride0) ok &= w.second == kSplashStride;
      if (w.first == kMdp + kPipes[1].base + kSrcFormat) ok &= w.second == 0x000237ffu;
      if (w.first == DpuModel::kFlush) ok &= w.second == 0x3;
    }
    CHECK(ok);
    CHECK(r.dpu.en == 0);   // the vsync enable only while a flush is pending
  }
  {   // polled
    Rig r;
    r.f.cfg.level = 1;
    r.f.cfg.irq = false;
    r.hw.irq = false;
    CHECK(r.f.ladder(r.s, r.m, false) && r.hw.handled == 0);
  }
  {   // a flush that never latches: failed, nothing more
    Rig r;
    r.f.cfg.level = 4;
    r.dpu.latchNever = true;
    CHECK(!r.f.ladder(r.s, r.m, false) && r.f.state == State::failed && r.hw.said("did NOT latch") && r.smmu.writes.empty());
  }
  {   // an underrun before any flip: stopped
    Rig r;
    r.f.cfg.level = 1;
    r.dpu.underrunNext = true;
    CHECK(!r.f.ladder(r.s, r.m, false) && r.hw.said("an underrun before any flip"));
    Rig q;
    q.f.cfg.level = 1;
    q.f.cfg.underrun = false;
    q.dpu.underrunNext = true;
    CHECK(q.f.ladder(q.s, q.m, false));
  }
  {   // another block holds the MDSS line: no interrupt wanted
    Rig r;
    r.dpu.mdssOther = 1u << 4;
    r.f.cfg.level = 1;
    CHECK(r.f.ladder(r.s, r.m, false) && !r.f.interruptWanted() && !r.hw.attached && r.hw.handled == 0);
    CHECK(r.hw.said("another block holds the line"));
  }
  {   // the status does not latch with its enable off: underruns enabled to latch
    Rig r;
    r.dpu.rawLatch = false;
    r.f.cfg.level = 1;
    r.hw.irq = false;
    r.f.cfg.irq = false;
    CHECK(r.f.setup(r.s) && !r.f.rawLatch && r.f.baseEn == kUnderrunBits && r.dpu.en == kUnderrunBits);
  }
  {   // step 2: 64 rows lower while held, then back; the addresses as found at the end
    Rig r;
    r.f.cfg.level = 2;
    r.f.cfg.holdMs = 100;
    CHECK(r.f.ladder(r.s, r.m, false) && r.hw.said("B1b step 2 passed"));
    CHECK(r.hw.said("address fc8c8000"));   // 0xfc800000 + 64 * 12800
    CHECK(r.dpu.act(0, kSrc0Addr) == uint32_t(kSplash) && r.dpu.act(1, kSrc0Addr) == uint32_t(kSplash) && r.smmu.writes.empty());
  }
  {   // step 3: the test pattern through window 0, then the bank as found
    Rig r;
    r.f.cfg.level = 3;
    r.f.cfg.holdMs = 100;
    r.f.cfg.minuteMs = 2000;
    std::vector<uint64_t> shown;
    CHECK(r.f.ladder(r.s, r.m, false) && r.hw.said("B1b step 3 passed"));
    CHECK(r.hw.testBuf.refs == 0 && r.hw.liveCookies == 0);
    CHECK(r.smmu.rd(r.smmu.cb()) == 0xe0 && r.smmu.rd(r.smmu.cb() + sm::kTtbr0Lo) == 0x12345000 && r.smmu.onlyBankWrites());
    CHECK(r.dpu.act(0, kSrc0Addr) == uint32_t(kSplash) && r.dpu.lastFetch[0] == kSplash);
  }
  {   // step 3, the pattern on the panel: what the DPU fetched is the buffer's pages
    Rig r;
    r.f.cfg.level = 3;
    CHECK(r.f.setup(r.s) && r.f.smmuStart(r.m, false));
    unsigned count = 0;
    void *cookie = nullptr;
    CHECK(r.hw.testBuffer(r.f.pages, sm::kSlotPages, &count, &cookie));
    const char *why = nullptr;
    CHECK(r.f.mapPages(0, count, &why));
    CHECK(r.f.flushTo(Target{sm::slotIova(0), kSplashStride, true}).ok);
    r.hw.advance(9000);
    const auto &tp = r.hw.testBuf.pages;
    CHECK(r.dpu.lastFetch.size() == 4 && r.dpu.lastFetch[0] == tp[0] && r.dpu.lastFetch[2] == tp[1] + 6400 % 4096);
    CHECK(r.dpu.lastFetch[3] == tp.back() + 4095 && !(r.smmu.rd(r.smmu.cb() + sm::kFsr) & sm::kFsrFaults));
    CHECK(r.dpu.act(0, kSrcFormat) == 0x000236ffu);   // alpha cleared on a surface
    CHECK(r.f.flushTo(Target{}).ok && r.dpu.act(0, kSrcFormat) == 0x000237ffu);
    r.hw.surfaceRelease(cookie);
  }
  {   // step 4 refused: tables not allocatable, bank changed since the survey
    Rig r;
    r.hw.allocFails = true;
    CHECK(!r.ready() && r.f.state == State::failed && r.hw.said("no memory for the tables"));
    BootTables boot;   // the bank turned on behind the survey's back, with an identity table (the display keeps fetching)
    boot.mem[0x9e000000 + 8 * 2] = 0x80000000ull | 0x401;
    boot.mem[0x9e000000 + 8 * 3] = 0xc0000000ull | 0x401;
    Rig q;
    q.smmu.boot = &boot;
    q.smmu.regs[q.smmu.cb() + sm::kTcr] = 32;
    q.smmu.regs[q.smmu.cb() + sm::kTcr2] = 0x38005;
    q.smmu.regs[q.smmu.cb() + sm::kTtbr0Lo] = 0x9e000000;
    q.smmu.regs[q.smmu.cb()] = 0xe1;
    CHECK(!q.ready() && q.hw.said("changed since the survey"));
  }
}

static void testService()
{
  Rig r;
  CHECK(r.ready() && r.hw.said("serving flips"));
  CHECK(r.smmu.rd(r.smmu.cb()) == 0x61);
  FakeSurface a(0x8d0000000ull, 2136ull * 12800), b(0x8e0000000ull, 2136ull * 12800), c(0x8f0000000ull, 2136ull * 12800),
      d(0x900000000ull + 0x4000000, 2136ull * 12800), e(0x910000000ull, 2136ull * 12800 + 16384);
  PianoDpuFlipRequest q = req(&a);
  CHECK(r.f.request(q) == kPianoDpuFlipShown && q.latchUs > 0 && q.latchUs < 8400);
  r.hw.advance(9000);
  CHECK(r.dpu.act(0, kSrc0Addr) == sm::slotIova(0) && r.dpu.act(1, kSrc0Addr) == sm::slotIova(0) && r.dpu.act(1, kSrcXy) == 1600);
  CHECK(r.dpu.lastFetch[0] == a.pages[0] && r.dpu.lastFetch[2] == a.pages[1] + 6400 % 4096 && r.dpu.lastFetch[3] == a.pages.back() + 4095);
  CHECK(a.refs == 1 && a.cleans == 1 && r.f.slots.shown == 0 && r.dpu.act(0, kSrcFormat) == 0x000236ffu);
  CHECK(r.hw.said("flip 1: 3200x2136 row 12800 -> window 0 iova 0x10000000 (mapped now)"));
  // B, then A again (its window kept), C, D: four windows.
  q = req(&b);
  CHECK(r.f.request(q) == kPianoDpuFlipShown && r.f.slots.shown == 1 && a.refs == 1);
  q = req(&a);
  CHECK(r.f.request(q) == kPianoDpuFlipShown && r.f.slots.shown == 0 && r.f.st.maps == 2);
  q = req(&c);
  CHECK(r.f.request(q) == kPianoDpuFlipShown && r.f.slots.shown == 2);
  q = req(&d);
  CHECK(r.f.request(q) == kPianoDpuFlipShown && r.f.slots.shown == 3 && r.f.slots.used() == 4);
  // E takes the least recently used window that is not on screen: B's (window 1). The TLB had B's translations of it.
  r.hw.advance(9000);
  q = req(&e);
  CHECK(r.f.request(q) == kPianoDpuFlipShown && r.f.slots.shown == 1 && b.refs == 0 && e.refs == 1 && r.f.st.evictions == 1);
  r.hw.advance(9000);
  CHECK(r.dpu.lastFetch[0] == e.pages[0] && r.dpu.lastFetch[3] == e.pages[(2135ull * 12800 + 12799) / 4096] + (2135ull * 12800 + 12799) % 4096);
  // E again: no flush, cleaned again.
  const unsigned flushes = r.dpu.flushWrites;
  q = req(&e);
  CHECK(r.f.request(q) == kPianoDpuFlipShown && r.dpu.flushWrites == flushes && e.cleans == 2 && r.f.st.reshows == 1);
  // Refusals: nothing written to the pipes.
  const size_t writes = r.dpu.writes.size();
  q = req(&a, 12800, 0x52476841);   // 'RGhA'
  CHECK(r.f.request(q) == kPianoDpuFlipFormat);
  q = req(&a, 12804);
  CHECK(r.f.request(q) == kPianoDpuFlipStride);
  q = req(&a, 0x10000);
  CHECK(r.f.request(q) == kPianoDpuFlipStride);
  q = req(&a, 12736);
  CHECK(r.f.request(q) == kPianoDpuFlipStride);
  q = req(&a);
  q.width = 1600;
  CHECK(r.f.request(q) == kPianoDpuFlipSize);
  q = req(&a);
  q.offset = 32;
  CHECK(r.f.request(q) == kPianoDpuFlipAlign);
  q = req(&a);
  q.planes = 2;
  CHECK(r.f.request(q) == kPianoDpuFlipPlanes);
  q = req(&a);
  q.version = 7;
  CHECK(r.f.request(q) == kPianoDpuFlipVersionMismatch);
  FakeSurface small(0x920000000ull, 2135ull * 12800);
  q = req(&small);
  CHECK(r.f.request(q) == kPianoDpuFlipSize);
  FakeSurface huge(0x930000000ull, 33ull << 20);
  q = req(&huge);
  CHECK(r.f.request(q) == kPianoDpuFlipSize && huge.refs == 0);
  FakeSurface broken(0x940000000ull, 2136ull * 12800);
  broken.mapFails = true;
  q = req(&broken);
  CHECK(r.f.request(q) == kPianoDpuFlipMemory && broken.refs == 0);
  CHECK(r.dpu.writes.size() == writes && r.f.slots.shown == 1);
  // A wider row (13312) and a surface larger than the panel.
  FakeSurface wide(0x950000000ull, 2200ull * 13312);
  q = req(&wide, 13312);
  q.width = 3328;
  q.height = 2200;
  CHECK(r.f.request(q) == kPianoDpuFlipShown);
  r.hw.advance(9000);
  CHECK((r.dpu.act(0, kYStride0) & 0xffffu) == 13312 && r.dpu.lastFetch[3] == wide.pages[(2135ull * 13312 + 12799) / 4096] + (2135ull * 13312 + 12799) % 4096);
  // Back to the boot framebuffer.
  q = req(nullptr);
  CHECK(r.f.request(q) == kPianoDpuFlipShown && r.f.slots.shown == -1 && r.dpu.act(0, kSrc0Addr) == uint32_t(kSplash));
  CHECK((r.dpu.act(0, kYStride0) & 0xffffu) == kSplashStride && r.dpu.act(0, kSrcFormat) == 0x000237ffu);
  const unsigned again = r.dpu.flushWrites;
  q = req(nullptr);
  CHECK(r.f.request(q) == kPianoDpuFlipShown && r.dpu.flushWrites == again);   // already there
  // All windows in use with one on screen and none free: the LRU one that is not shown goes.
  q = req(&a);
  CHECK(r.f.request(q) == kPianoDpuFlipShown);
  CHECK(r.f.slots.victim() >= 0 && r.f.slots.victim() != r.f.slots.shown);
  // The summary after a minute.
  r.hw.advance(61000000);
  q = req(&c);
  CHECK(r.f.request(q) == kPianoDpuFlipShown && r.hw.said("flips: ") && r.hw.said("copies avoided"));
  CHECK(r.smmu.onlyBankWrites() && r.hw.irqLive() && r.hw.strays == 0);
}

static void testClean()
{
  Rig r;
  CHECK(r.ready());
  FakeSurface a(0x8d0000000ull, 2136ull * 12800);
  a.cleanable = false;
  PianoDpuFlipRequest q = req(&a);
  CHECK(r.f.request(q) == kPianoDpuFlipShown && r.f.st.uncleaned == 1 && r.hw.said("without"));
  r.f.cfg.clean = 2;
  FakeSurface b(0x8e0000000ull, 2136ull * 12800);
  b.cleanable = false;
  q = req(&b);
  CHECK(r.f.request(q) == kPianoDpuFlipClean && r.f.slots.shown == 0);
  r.f.cfg.clean = 0;
  FakeSurface c(0x8f0000000ull, 2136ull * 12800);
  q = req(&c);
  CHECK(r.f.request(q) == kPianoDpuFlipShown && c.cleans == 0);
}

static void testConditionalClean()
{
  constexpr uint64_t pixels = 2136ull * 12800;
  constexpr uint64_t allocation = pixels + 8192;
  FakeSurface a(0x8d0000000ull, allocation), b(0x8e0000000ull, allocation), c(0x8f0000000ull, allocation);
  FakeSurface d(0x900000000ull, allocation), e(0x910000000ull, allocation);
  for (auto *surface : {&a, &b, &c, &d, &e}) surface->cacheMode = kSurfaceWriteCombined;
  Rig r;
  r.f.cfg.cleanSkip = true;
  CHECK(r.ready());
  const auto show = [&](FakeSurface &surface, bool complete = true) {
    auto q = req(&surface);
    return r.f.request(q, complete);
  };

  r.hw.traceClean = true;
  for (int i = 0; i < 5; ++i) {
    for (auto *surface : {&a, &b, &c}) {
      r.hw.cleanEvents.clear();
      r.hw.cleanEvents.emplace_back(i % 2 ? "CPU published" : "GPU retired");
      CHECK(show(*surface) == kPianoDpuFlipShown);
      const auto &events = r.hw.cleanEvents;
      const auto check = std::find(events.begin(), events.end(), "check");
      const auto clean = std::find(events.begin(), events.end(), "clean");
      const auto flush = std::find(events.begin(), events.end(), "flush");
      CHECK(check < flush && flush != events.end());
      CHECK(std::find(check, flush, "barrier") != flush);
      if (i == 0) CHECK(check < clean && clean < flush);
      else CHECK(clean == events.end());
    }
  }
  CHECK(r.f.st.maps == 3 && r.f.st.cleanInits == 3 && r.f.st.cleans == 3 && r.f.st.cleanSkips == 12);
  CHECK(r.f.st.cleanUs == 300 && r.f.st.cleanCheckUs >= 150);
  CHECK(r.ram.cleans >= 3 && r.smmu.onlyBankWrites());

  r.hw.cleanEvents.clear();
  CHECK(show(c) == kPianoDpuFlipShown && r.f.st.cleanSkips == 13);
  CHECK((r.hw.cleanEvents == std::vector<std::string>{"check", "barrier"}));
  auto q = req(&c);
  q.offset = 4096;
  CHECK(r.f.request(q, true) == kPianoDpuFlipShown && r.f.current.base % sm::kSlotBytes == 4096);
  CHECK(r.f.st.cleanInits == 3 && r.f.st.cleanSkips == 14);
  q.offset = UINT64_MAX - 63;
  CHECK(r.f.request(q, true) == kPianoDpuFlipSize && r.f.st.cleanSkips == 14);

  // The last backing page is outside the pixel span. It still invalidates the epoch.
  r.hw.nonWcPage = c.pages.back();
  CHECK(show(c) == kPianoDpuFlipShown && r.f.st.cleanReasons[unsigned(CleanReason::attributes)] == 1);
  r.hw.nonWcPage = 0;
  CHECK(show(c) == kPianoDpuFlipShown && r.f.st.cleanInits == 4);
  c.cacheMode = 0x700;
  CHECK(show(c) == kPianoDpuFlipShown && r.f.st.cleanReasons[unsigned(CleanReason::mode)] == 1);
  c.cacheMode = kSurfaceWriteCombined;
  CHECK(show(c, false) == kPianoDpuFlipShown && r.f.st.cleanReasons[unsigned(CleanReason::handoff)] == 1);
  CHECK(show(c) == kPianoDpuFlipShown && r.f.st.cleanInits == 5);

  r.f.cfg.forceFullClean = true;
  r.hw.cleanEvents.clear();
  CHECK(show(c) == kPianoDpuFlipShown && r.f.st.cleanReasons[unsigned(CleanReason::forced)] == 1);
  CHECK(std::count(r.hw.cleanEvents.begin(), r.hw.cleanEvents.end(), "clean") == 1);
  CHECK(r.f.st.cleanSkips == 14 && !r.f.cleanEpochs[r.f.slots.shown].initialized);
  r.f.cfg.forceFullClean = false;
  CHECK(show(c) == kPianoDpuFlipShown && r.f.st.cleanInits == 6);
  r.hw.failCleanBytes = allocation;   // the required initial clean fails; the scanout-only fallback works
  CHECK(show(d) == kPianoDpuFlipShown && r.f.st.cleanReasons[unsigned(CleanReason::initialClean)] == 1);
  CHECK(r.f.st.cleanFailures == 1 && r.f.st.cleanInits == 6 && r.f.st.cleanFull == 5);
  r.hw.failCleanBytes = UINT64_MAX;
  CHECK(show(e) == kPianoDpuFlipClean && r.f.st.cleanFailures == 3 && !r.f.st.uncleaned);
  CHECK(r.f.slots.slot[r.f.slots.shown].key == &d && r.f.st.cleanSkips == 14);
  CHECK(a.refs == 0 && r.f.st.evictions == 1);
  r.hw.failCleanBytes = 0;
  CHECK(show(e) == kPianoDpuFlipShown && r.f.st.cleanInits == 7);
  CHECK(show(a) == kPianoDpuFlipShown && r.f.st.cleanInits == 8 && a.refs == 1);
  q = req(&a);
  q.memory = &q;   // new descriptor for the same surface identity
  CHECK(r.f.request(q, true) == kPianoDpuFlipShown && r.f.st.cleanInits == 9 && a.refs == 2);
  CHECK(show(a) == kPianoDpuFlipShown && r.f.st.cleanInits == 10);

  e.mapFails = true;
  q = req(&e);
  q.memory = &q;
  CHECK(r.f.request(q, true) == kPianoDpuFlipMemory && r.f.st.cleanInits == 10);
  // The failed replacement invalidated e's old epoch. Initialize it again before testing a failed skip.
  CHECK(show(e) == kPianoDpuFlipShown && r.f.st.cleanInits == 11);
  r.dpu.latchNever = true;
  // A successful acquisition clean preceding a failed latch is a pass, but never a shown initialization.
  c.cacheMode = kSurfaceWriteCombined;
  CHECK(show(c) == kPianoDpuFlipLatch && r.f.st.cleanInits == 11 && r.f.st.cleanSkips == 14 && r.f.st.cleanFull == 5);
  CHECK(r.f.st.flips + r.f.st.reshows == r.f.st.cleanInits + r.f.st.cleanSkips + r.f.st.cleanFull);
}

static void testBackingChangesDuringClean()
{
  FakeSurface frame(0x8d0000000ull, 2136ull * 12800);
  frame.cacheMode = kSurfaceWriteCombined;
  Rig r;
  r.f.cfg.cleanSkip = true;
  r.f.cfg.cleanThreads = 4;
  CHECK(r.ready());
  auto q = req(&frame);
  CHECK(r.f.request(q, true) == kPianoDpuFlipShown);
  const int shown = r.f.slots.shown;
  const auto target = r.f.current;

  int replacement;
  q.memory = &replacement;
  r.hw.failBackingCheck = r.hw.backingChecks + 2;
  CHECK(r.f.request(q, true) == kPianoDpuFlipStale);
  const int staged = r.f.slots.find(q.surface, q.memory);
  CHECK(staged >= 0 && staged != shown);
  CHECK(r.f.slots.shown == shown && r.f.slots.pending < 0 && sameTarget(r.f.current, target));
  CHECK(!r.f.cleanEpochs[shown].initialized && !r.f.cleanEpochs[staged].initialized);
  CHECK(frame.refs == 2 && r.f.st.cleanInits == 1 && r.f.st.cleans == 2);
  CHECK(r.f.request(q, true) == kPianoDpuFlipShown && r.f.st.cleanInits == 2 && r.f.st.cleans == 3);
  CHECK(r.f.request(q, true) == kPianoDpuFlipShown && r.f.st.cleanSkips == 1);

  // Exercise the legacy four-band split that the M2 aperture path bypasses.
  // The final band has a partial line, as an unaligned alias can.
  constexpr size_t bytes = 1024 * 1024 + 17;
  auto alias = std::make_unique<uint8_t[]>(bytes);
  auto *const base = alias.get();
  std::array<std::thread, 4> workers;
  for (unsigned i = 0; i < workers.size(); ++i) {
    const Band band = cleanBand(bytes, i, unsigned(workers.size()), 64);
    workers[i] = std::thread([=] { std::memset(base + band.begin, int(i + 1), band.end - band.begin); });
  }
  for (auto &worker : workers) worker.join();
  for (unsigned i = 0; i < workers.size(); ++i) {
    const Band band = cleanBand(bytes, i, unsigned(workers.size()), 64);
    CHECK(band.begin < band.end && band.end <= bytes);
    CHECK(std::all_of(base + band.begin, base + band.end, [=](uint8_t value) { return value == i + 1; }));
  }
  alias.reset();
}

static void testVariants()
{
  {   // VIG1 by its address (+6400), SRC_XY 0
    Rig r(1);
    CHECK(r.ready());
    FakeSurface a(0x8d0000000ull, 2136ull * 13312);
    PianoDpuFlipRequest q = req(&a, 13312);
    CHECK(r.f.request(q) == kPianoDpuFlipShown);
    CHECK(r.dpu.act(1, kSrc0Addr) == sm::slotIova(0) + 6400 && r.dpu.act(0, kSrc0Addr) == sm::slotIova(0));
    q = req(nullptr);
    CHECK(r.f.request(q) == kPianoDpuFlipShown && r.dpu.act(1, kSrc0Addr) == uint32_t(kSplash) + 6400);
  }
  {   // one DMA pipe, multirect: SRC0 and SRC1, both stride halves, the DMA0 flush bit
    Rig r(2);
    CHECK(r.ready() && r.f.path.count == 1 && r.f.path.rects == 2 && r.f.path.flushMask == (1u << 11) && !r.f.path.alpha);
    FakeSurface a(0x8d0000000ull, 2136ull * 12800);
    PianoDpuFlipRequest q = req(&a);
    CHECK(r.f.request(q) == kPianoDpuFlipShown);
    CHECK(r.dpu.act(4, kSrc0Addr) == sm::slotIova(0) && r.dpu.act(4, kSrc1Addr) == sm::slotIova(0) + 6400);
    CHECK(r.dpu.act(4, kYStride0) == (12800u << 16 | 12800u));
    r.hw.advance(9000);
    CHECK(r.dpu.lastFetch.size() == 4 && r.dpu.lastFetch[2] == a.pages[1] + 6400 % 4096);
    q = req(nullptr);
    CHECK(r.f.request(q) == kPianoDpuFlipShown && r.dpu.act(4, kSrc1Addr) == uint32_t(kSplash) + 6400);
  }
  {   // the flush override
    Rig r;
    r.f.cfg.flush = 0x20003;
    r.f.cfg.level = 1;
    CHECK(r.f.ladder(r.s, r.m, false) && r.f.path.flushMask == 0x20003);
  }
  {   // not flippable: command mode, no splash pipe, an RGBA format
    Rig r;
    r.dpu.regs[kMdp + kCtlBase + kCtlTop] |= 1u << 17;
    survey(r.s, [&](uint64_t pa) { return r.dpu.rd(pa); });
    CHECK(!flipPath(r.s, 0).ok);
    Rig q;
    q.dpu.regs[kMdp + kPipes[0].base + kUnpack] = 0x03010002;
    survey(q.s, [&](uint64_t pa) { return q.dpu.rd(pa); });
    CHECK(!flipPath(q.s, 0).ok);
    Rig z;
    z.dpu.regs[kMdp + kPipes[0].base + kSrc0Addr] = 0x10000000;
    z.dpu.regs[kMdp + kPipes[1].base + kSrc0Addr] = 0x10000000;
    survey(z.s, [&](uint64_t pa) { return z.dpu.rd(pa); });
    CHECK(!flipPath(z.s, 0).ok);
  }
  CHECK(rectAddress(6400, Target{0x10000000, 13312, true}) == 0x10000000 + 6400);
  CHECK(rectAddress(10 * 12800 + 6400, Target{0x10000000, 13312, true}) == 0x10000000 + 10 * 13312 + 6400);
}

static void testSafety()
{
  {   // a flip that never latches: reverted (the revert does not latch either: windows and translation stay), off for the boot
    Rig r;
    CHECK(r.ready());
    FakeSurface a(0x8d0000000ull, 2136ull * 12800);
    PianoDpuFlipRequest q = req(&a);
    r.dpu.latchNever = true;
    CHECK(r.f.request(q) == kPianoDpuFlipLatch && r.f.state == State::failed);
    CHECK(r.hw.said("did NOT latch") && r.f.smmuOn && a.refs == 1);   // the pipe may fetch window 0: nothing let go
    CHECK(r.hw.said("revert: the boot framebuffer did NOT latch"));
    q = req(&a);
    CHECK(r.f.request(q) == kPianoDpuFlipOff);
    q = req(nullptr);
    CHECK(r.f.request(q) == kPianoDpuFlipShown);
  }
  {   // a missed latch whose revert latches: translation as found, the surfaces let go
    Rig r;
    CHECK(r.ready());
    FakeSurface a(0x8d0000000ull, 2136ull * 12800), b(0x8e0000000ull, 2136ull * 12800);
    PianoDpuFlipRequest q = req(&a);
    CHECK(r.f.request(q) == kPianoDpuFlipShown);
    r.f.cfg.latchMs = 5;   // shorter than a frame: this flip "misses", the revert gets 5 ms too...
    q = req(&b);
    const uint32_t res = r.f.request(q);
    CHECK(res == kPianoDpuFlipLatch && r.f.state == State::failed);
  }
  {   // an SMMU fault at a flip: reverted, translation back as found, every window let go
    Rig r;
    CHECK(r.ready());
    FakeSurface a(0x8d0000000ull, 2136ull * 12800), b(0x8e0000000ull, 2136ull * 12800);
    PianoDpuFlipRequest q = req(&a);
    CHECK(r.f.request(q) == kPianoDpuFlipShown);
    r.smmu.faultAfter = 1;
    q = req(&b);
    CHECK(r.f.request(q) == kPianoDpuFlipFault && r.f.state == State::failed && !r.f.smmuOn);
    CHECK(a.refs == 0 && b.refs == 0 && r.hw.liveCookies == 0 && r.smmu.rd(r.smmu.cb()) == 0xe0);
    CHECK(r.dpu.act(0, kSrc0Addr) == uint32_t(kSplash) && r.hw.said("revert: done"));
    r.hw.advance(9000);
    CHECK(r.dpu.lastFetch[0] == kSplash && r.smmu.onlyBankWrites());
  }
  {   // an underrun at a flip
    Rig r;
    CHECK(r.ready());
    FakeSurface a(0x8d0000000ull, 2136ull * 12800);
    r.dpu.underrunNext = true;
    PianoDpuFlipRequest q = req(&a);
    CHECK(r.f.request(q) == kPianoDpuFlipUnderrun && r.f.state == State::failed && a.refs == 0 && !r.f.smmuOn);
  }
  {   // the watch: a fault while a surface is shown
    Rig r;
    CHECK(r.ready());
    FakeSurface a(0x8d0000000ull, 2136ull * 12800);
    PianoDpuFlipRequest q = req(&a);
    CHECK(r.f.request(q) == kPianoDpuFlipShown && r.f.watching());
    r.f.watch();
    CHECK(r.f.state == State::ready);
    r.smmu.faultAfter = 1;
    r.smmu.tlb.clear();
    r.hw.advance(9000);
    r.f.watch();
    CHECK(r.f.state == State::failed && a.refs == 0 && r.hw.said("watch: SMMU fault") && !r.f.watching());
  }
  {   // the watch: an underrun the handler cleared (sticky bits)
    Rig r;
    CHECK(r.ready());
    r.f.cfg.cleanSkip = true;
    FakeSurface a(0x8d0000000ull, 2136ull * 12800);
    PianoDpuFlipRequest q = req(&a);
    CHECK(r.f.request(q) == kPianoDpuFlipShown);
    r.hw.sticky |= 1u << 28;
    r.f.watch();
    CHECK(r.f.state == State::failed && r.hw.said("underrun") && r.f.st.cleanUnderruns == 1);
  }
}

static void testIrq()
{
  DpuModel d;
  auto rd = [&](uint64_t pa) { return d.rd(pa); };
  auto wr = [&](uint64_t pa, uint32_t v) { d.wr(pa, v); };
  CHECK(serviceIrq(rd, wr) == 0);                         // nothing pending: a stray
  d.status = kVsyncIntf1 | 1u << 29;
  CHECK(serviceIrq(rd, wr) == 0);                         // pending but not enabled: the line is low, a stray
  d.en = kVsyncIntf1;
  CHECK(serviceIrq(rd, wr) == kVsyncIntf1 && d.status == 1u << 29);   // ours cleared, the rest kept
  d.mdssOther = 1u << 4;
  CHECK(serviceIrq(rd, wr) == 0);                         // DSI0's: not the DPU's
  // Interrupts that never come: three misses, then polled; the flips still latch.
  Rig r;
  CHECK(r.ready());
  r.hw.deliver = false;
  FakeSurface a(0x8d0000000ull, 2136ull * 12800), b(0x8e0000000ull, 2136ull * 12800);
  PianoDpuFlipRequest q = req(&a);
  CHECK(r.f.request(q) == kPianoDpuFlipShown && q.latchUs < 11000);
  for (int i = 0; i < 4 && r.hw.irqLive(); ++i) {
    q = req(i & 1 ? &a : &b);
    CHECK(r.f.request(q) == kPianoDpuFlipShown);
  }
  CHECK(!r.hw.irqLive());
  q = req(&a);
  CHECK(r.f.request(q) == kPianoDpuFlipShown);
}

// 2026-11-15 (zcflip1, zcflip-nc1): WindowServer's three frames got windows 0/1/2 at the first flips and kept them (a window is kept
// for the next flip of its surface, also once the boot framebuffer is back). Prepared kIODirectionOut, each was "prepared read only"
// for as long, and NativeGopDisplay's copy of it (a prepare with the memory's own direction) was refused: every copied frame black.
// Now a window prepares with the memory's own direction and only falls back to read-only, so a copy of any flipped surface prepares.
static void testSharedPrepare()
{
  {   // the model: the tablet's failure, and the rule's way out of it
    PrepareModel m;
    CHECK(m.prepare(true) && m.readOnly);           // the old window prepare: read-only first
    CHECK(!m.prepare(false) && m.refusals == 1);    // the copy: refused ("prepared read only")
    CHECK(m.prepareShared() == pianoPrepareReadOnly && m.wired == 2);   // the rule: read-only as a fallback
    m.complete();
    m.complete();
    CHECK(m.wired == 0 && !m.readOnly && m.prepare(false) && !m.readOnly);   // the last complete clears the mark
    m.complete();
    PrepareModel locked;
    locked.writable = false;
    CHECK(locked.prepareShared() == pianoPrepareReadOnly && locked.readOnly);   // cannot be written: read-only is all there is
    PrepareModel broken;
    broken.broken = true;
    CHECK(broken.prepareShared() == pianoPrepareNone && broken.wired == 0);   // refused both ways: nothing to complete
  }
  Rig r;
  CHECK(r.ready());
  CHECK(r.hw.said("prepared with its own direction"));
  FakeSurface a(0x8d0000000ull, 2136ull * 12800), b(0x8e0000000ull, 2136ull * 12800), c(0x8f0000000ull, 2136ull * 12800);
  for (FakeSurface *s : {&a, &b, &c, &a, &b, &c}) {   // the boot's first frames: each takes a window once, then is shown again
    PianoDpuFlipRequest q = req(s);
    CHECK(r.f.request(q) == kPianoDpuFlipShown);
    r.hw.advance(9000);
  }
  CHECK(r.f.st.maps == 3 && a.md.wired == 1 && b.md.wired == 1 && c.md.wired == 1);
  CHECK(!a.md.readOnly && !b.md.readOnly && !c.md.readOnly && r.hw.readOnlyPrepares == 0);
  PianoDpuFlipRequest back = req(nullptr);   // a cursor shows: the frame is copied into the boot framebuffer, that goes back on the panel
  CHECK(r.f.request(back) == kPianoDpuFlipShown && r.f.slots.shown == -1);
  CHECK(a.refs == 1 && b.refs == 1 && c.refs == 1);   // the windows keep their surfaces (and their prepares) for the next flips
  for (FakeSurface *s : {&a, &b, &c}) {   // the copy thread's map of each: prepared with the memory's own direction, no refusal
    CHECK(s->md.prepareShared() == pianoPrepareShared && s->md.refusals == 0);
    s->md.complete();
  }
  // The copy had a surface first (its kept map), then the flip: both shared, the copy's map stays good.
  FakeSurface d(0x900000000ull + 0x4000000, 2136ull * 12800);
  CHECK(d.md.prepareShared() == pianoPrepareShared);
  PianoDpuFlipRequest q = req(&d);
  CHECK(r.f.request(q) == kPianoDpuFlipShown && d.md.wired == 2 && !d.md.readOnly && r.hw.readOnlyPrepares == 0);
  d.md.complete();
  // Someone else prepared a surface read-only first: the window falls back to read-only (counted), the flip is shown.
  FakeSurface e(0x910000000ull, 2136ull * 12800);
  CHECK(e.md.prepare(true));
  q = req(&e);
  CHECK(r.f.request(q) == kPianoDpuFlipShown && r.hw.readOnlyPrepares == 1 && e.md.wired == 2 && e.md.refusals == 1);
  // A surface whose memory cannot be prepared at all: refused as memory, nothing held.
  FakeSurface g(0x920000000ull, 2136ull * 12800);
  g.md.broken = true;
  q = req(&g);
  CHECK(r.f.request(q) == kPianoDpuFlipMemory && g.refs == 0 && g.md.wired == 0 && r.hw.said("not mapped: prepare failed"));
  // An evicted window completed its prepare: each surface is held once per window it has (e also by its other holder).
  CHECK(r.f.st.evictions >= 1);
  for (FakeSurface *s : {&a, &b, &c, &d}) CHECK(s->md.wired == unsigned(s->refs));
  CHECK(e.md.wired == unsigned(e.refs) + 1 && e.refs == 1);
}

static void testCheckSurface()
{
  PianoDpuFlipRequest q = req(nullptr);
  CHECK(checkSurface(q).result == kPianoDpuFlipShown && checkSurface(q).bytes == 2135ull * 12800 + 12800);
  q.rowBytes = 15360;   // the widest row whose 2136 rows still fit a 32 MiB window with the guard
  CHECK(checkSurface(q).result == kPianoDpuFlipShown);
  q.rowBytes = 0xffc0;
  CHECK(checkSurface(q).result == kPianoDpuFlipSize);
  // a raw '&BGA' request (its producer did not normalize it) is still refused by format, so it is copied
  q = req(nullptr);
  q.format = 0x26424741u;
  CHECK(checkSurface(q).result == kPianoDpuFlipFormat);
  // the normalized one ('BGRA' at plane 0's rows, one plane) passes exactly as a plain 'BGRA' frame
  q.format = kFourccBgra;
  q.planes = 1;
  q.rowBytes = 12800;
  CHECK(checkSurface(q).result == kPianoDpuFlipShown);
  q.rowBytes = 3200;   // the top-level row flip4 logged for '&BGA': not a pixel pitch, refused as a stride
  CHECK(checkSurface(q).result == kPianoDpuFlipStride);
  q = req(nullptr);
  q.size = 8;
  CHECK(checkSurface(q).result == kPianoDpuFlipVersionMismatch);
  CHECK(std::strcmp(pianoDpuFlipResultName(kPianoDpuFlipUnderrun), "underrun") == 0 && std::strcmp(pianoDpuFlipResultName(99), "?") == 0);
}


// piano-dpu-cadence and piano-dpu-clean-threads' portable parts (DpuCadence.h), then the flipper's cadence on the 120 Hz model.
static void testCadence()
{
  Hist h;
  CHECK(h.pct(500) == 0 && h.n == 0);
  for (int i = 0; i < 90; ++i) h.add(8333);
  for (int i = 0; i < 9; ++i) h.add(16666);
  h.add(70000);   // overflow bucket
  CHECK(h.n == 100 && h.maxUs == 70000);
  CHECK(h.pct(500) == 8500 && h.pct(900) == 8500 && h.pct(950) == 16750 && h.pct(990) == 16750 && h.pct(1000) == 70000);
  uint64_t band[6];
  h.bands(band);
  CHECK(band[0] == 90 && band[1] == 0 && band[2] == 9 && band[3] == 0 && band[4] == 0 && band[5] == 1);
  CHECK(h.atMost(9500) == 90 && h.atMost(8250) == 0 && h.atMost(8333) == 90);
  Hist edges;
  for (uint64_t us : {0, 250, 251, 9500, 9501, 50000, 50001}) edges.add(us);
  edges.bands(band);
  CHECK(edges.atMost(250) == 2 && edges.atMost(50000) == 6 && edges.atMost(50001) == 7);
  CHECK(edges.pct(1000) == 50001 && band[0] == 4 && band[1] == 1 && band[5] == 2);
  Hist full;
  full.b[0] = UINT32_MAX;
  full.n = UINT32_MAX;
  full.add(1);
  full.add(UINT64_MAX);
  full.add(251);
  CHECK(full.atMost(250) == UINT32_MAX && full.n == uint64_t(UINT32_MAX) + 2 && full.sumUs == UINT64_MAX);
  CHECK(full.pct(1000) == UINT64_MAX);
  Hist one;
  one.add(12);
  CHECK(one.pct(500) == 250 && one.pct(999) == 250);
  // cleanBand: n bands of whole lines cover [0, bytes) exactly once, in order
  for (uint64_t bytes : {uint64_t(2136) * 12800, uint64_t(64), uint64_t(65), uint64_t(1) << 20, uint64_t(1000003)})
    for (unsigned n = 1; n <= 8; ++n) {
      uint64_t at = 0;
      bool ok = true;
      for (unsigned i = 0; i < n; ++i) {
        const Band b = cleanBand(bytes, i, n, 64);
        ok = ok && b.begin == at && b.end >= b.begin && (b.begin % 64) == 0 && (i + 1 == n || b.end % 64 == 0);
        at = b.end;
      }
      CHECK(ok && at == bytes);
    }
  CHECK(cleanBand(100, 3, 2, 64).end == 0 && cleanBand(100, 0, 0, 64).end == 0);
  const Band large = cleanBand(UINT64_MAX, UINT32_MAX - 1, UINT32_MAX, 1);
  CHECK(large.begin == UINT64_MAX - (uint64_t(UINT32_MAX) + 2) && large.end == UINT64_MAX);
  const Band partial = cleanBand(UINT64_MAX, 7, 8, 64);
  CHECK(partial.begin == (UINT64_MAX / 8 + 1) * 7 && partial.end == UINT64_MAX);
  // the flipper: two surfaces in turn, one flip per frame (8333 us), then one flip every 10 ms (each lands a frame later)
  Rig r;
  CHECK(r.ready());
  r.f.cfg.cadenceS = 1;
  FakeSurface a(0x8d0000000ull, 2136ull * 12800), b(0x8e0000000ull, 2136ull * 12800);
  for (int i = 0; i < 120; ++i) {
    PianoDpuFlipRequest q = req(i & 1 ? &b : &a);
    CHECK(r.f.request(q) == kPianoDpuFlipShown);
  }
  CHECK(r.f.cad.flips + r.f.cad.lines > 0);
  r.f.cadenceReport(true);
  CHECK(r.hw.said("cadence 1:") || r.hw.said("cadence 2:"));
  CHECK(r.hw.said("p50 8500 "));
  CHECK(r.hw.said(" cpu: clean p50 ") && r.hw.said("; arrive p50 "));
  // each line well under the console's 256-byte line ("PianoDpu: " + the note), the run of gpu-hz120-1 lost the tail of a longer one
  for (const std::string &n : r.hw.notes)
    if (n.find("cadence ") != std::string::npos) CHECK(n.size() + 10 < 240);
  for (int i = 0; i < 60; ++i) {
    r.hw.advance(10000);
    PianoDpuFlipRequest q = req(i & 1 ? &b : &a);
    CHECK(r.f.request(q) == kPianoDpuFlipShown);
  }
  r.f.cadenceReport(true);
  CHECK(r.hw.said("p50 16750 "));
  // the same surface again is not a new frame: counted as shown again
  const uint64_t flips = r.f.cad.flips;
  PianoDpuFlipRequest q = req(r.f.slots.shown == 0 ? &a : &b);
  r.f.request(q);
  CHECK(r.f.cad.flips == flips);
  // off: nothing counted, no line
  Rig off;
  CHECK(off.ready());
  PianoDpuFlipRequest q2 = req(&a);
  off.f.request(q2);
  CHECK(off.f.cad.flips == 0 && !off.hw.said("cadence "));
}

// piano-dpu-flip-ring: one record per latched new surface, none for a reshow or a refused flip, nothing without slots.
static void testFlipRing()
{
  Rig r;
  CHECK(r.ready());
  std::vector<flipring::Entry> slots(64);
  r.f.ring.capacity = 64;
  r.f.ring.slots = slots.data();
  FakeSurface a(0x8d0000000ull, 2136ull * 12800), b(0x8e0000000ull, 2136ull * 12800);
  for (int i = 0; i < 40; ++i) {
    r.hw.advance(8333);
    PianoDpuFlipRequest q = req(i & 1 ? &b : &a);
    CHECK(r.f.request(q) == kPianoDpuFlipShown);
  }
  CHECK(r.f.ring.total == r.f.st.flips && r.f.st.flips == 40);
  flipring::Entry out[64];
  uint64_t first = 0, seen = 0;
  const uint32_t n = r.f.ring.snapshot(out, 64, &first, &seen);
  CHECK(n == 40 && first == 0 && seen == 40);
  for (uint32_t i = 1; i < n; ++i) CHECK(out[i].us > out[i - 1].us);
  // the same surface again is shown again, not recorded; a refused request is not recorded
  PianoDpuFlipRequest again = req(r.f.slots.shown == 0 ? &a : &b);
  CHECK(r.f.request(again) == kPianoDpuFlipShown);
  PianoDpuFlipRequest bad = req(&a);
  bad.width = 0;
  CHECK(r.f.request(bad) != kPianoDpuFlipShown);
  CHECK(r.f.ring.total == 40);
  // off (the default): no slots, nothing recorded
  Rig off;
  CHECK(off.ready());
  PianoDpuFlipRequest q2 = req(&a);
  CHECK(off.f.request(q2) == kPianoDpuFlipShown);
  CHECK(!off.f.ring.on() && off.f.ring.total == 0);
}

static void directCrossbar(Rig &r)
{
  // The inherited split crossbar must match the base-only plan on both mixers.
  const auto base = overlay::makePlan({true, 6});
  for (unsigned i = 0; i < 2; ++i) {
    const uint64_t lm = kMdp + kLmBase + i * kLmStride;
    r.dpu.regs[lm + kLmBgSrcSel] = base.lm[i].bgSource;
    for (unsigned st = 0; st < kLmStages; ++st) {
      const uint64_t reg = lm + lmStage(st);
      const auto &stage = base.lm[i].fg[st];
      r.dpu.regs[reg + kLmFgSrcSel] = stage.source;
      r.dpu.regs[reg + kLmBlendOp] = stage.op;
      r.dpu.regs[reg + kLmConstAlpha] = stage.constAlpha;
    }
    r.dpu.regs[kMdp + kPipes[i].base + kOutXy] = base.base[i].outXY();
  }

  for (unsigned link : {1u, 2u}) {
    const uint64_t intf = kMdp + kIntfBase + link * kIntfStride;
    r.dpu.regs[intf + kIntfHsyncCtl] = 576u << 16;
    r.dpu.regs[intf + kIntfVsyncPeriod] = 576u * 2310u;
    r.dpu.regs[intf + kIntfLineCount] = 100;
    r.dpu.regs[intf + kIntfEn] = 1;
  }
}

static void testLatchTimer()
{
  const auto polls = [](bool enabled, bool irq) {
    Rig r;
    r.hw.irq = irq;
    r.f.cfg.latch2Stage = enabled;
    CHECK(r.ready() && r.hw.latchSleeps.empty());
    unsigned total = 0, worst = 0;
    for (unsigned i = 0; i < 64; ++i) {
      const uint64_t edge = r.hw.nextFrame;
      r.hw.advance(edge - r.hw.nowUs() - 6237 + i % 7 * 411);
      if (!irq) r.hw.extraLatchSleepUs = 13 + i % 4 * 7;
      const Latch l = r.f.flushTo(Target{});
      CHECK(l.ok && r.hw.nowUs() >= edge);
      total += l.slices;
      const unsigned delay = unsigned(r.hw.nowUs() - edge);
      if (delay > worst) worst = delay;
      if (irq) CHECK(l.irqs == 1 && r.hw.latchSleeps.empty());
    }
    return std::array<unsigned, 2>{total, worst};
  };
  const auto baseline = polls(false, false), adaptive = polls(true, false);
  const auto irqBaseline = polls(false, true), irqAdaptive = polls(true, true);
  CHECK(adaptive[0] * 4 < baseline[0] * 3 && adaptive[1] <= 150 && baseline[1] > 150);
  CHECK(irqBaseline == irqAdaptive && irqAdaptive[0] == 64);

  Rig r;
  r.hw.irq = false;
  r.f.cfg.latch2Stage = true;
  directCrossbar(r);
  CHECK(r.ready());
  const auto begin = [&] {
    r.hw.advance(r.hw.nextFrame - r.hw.nowUs() - 2300);
    r.hw.latchSleeps.clear();
  };
  const auto coarse = [&] { return !r.hw.latchSleeps.empty() && r.hw.latchSleeps.front() > 150; };
  const auto fine = [&] { return !r.hw.latchSleeps.empty() && r.hw.latchSleeps.front() == 150; };
  const auto submit = [&] { return r.f.flushTo(Target{}); };

  begin();
  r.dpu.frameCount = UINT32_MAX;
  CHECK(submit().ok && fine());      // cold acquisition, including 32-bit counter wrap
  begin();
  r.hw.extraLatchSleepUs = 900;
  CHECK(submit().ok && coarse());    // coarse wake after hardware accepted the flip
  begin();
  CHECK(submit().ok && fine());      // overshoot never trains the phase
  begin();
  CHECK(submit().ok && coarse());    // one fine frame heals
  r.hw.advance(uint64_t(r.hw.frameUs) * 17);
  begin();
  CHECK(submit().ok && fine());      // stale after 16 frames

  for (unsigned link : {1u, 2u})
    r.dpu.regs[kMdp + kIntfBase + link * kIntfStride + kIntfVsyncPeriod] *= 2;
  r.hw.frameUs = 16667;
  begin();
  CHECK(submit().ok && fine());      // timing changed, invalidating the old phase
  begin();
  CHECK(submit().ok && coarse());    // learn and predict at the new rate
  begin();
  r.dpu.latchNever = true;
  const Latch timeout = submit();
  CHECK(!timeout.ok && coarse() && timeout.us == 50000);
  r.dpu.latchNever = false;
  begin();
  CHECK(submit().ok && fine());      // a real latch timeout invalidates the anchor

  begin();
  const uint32_t before = r.dpu.frameCount;
  CHECK(r.f.flushTo(Target{}, r.f.path.flushMask).ok && coarse());
  CHECK(uint32_t(r.dpu.frameCount - before) == 2);   // bonded retire needs acceptance and drain
  begin();
  r.dpu.rightStalled = true;
  CHECK(!r.f.flushTo(Target{}, r.f.path.flushMask).ok && coarse());
  r.dpu.rightStalled = false;

  const uint64_t intf = kMdp + kIntfBase + kIntfStride;
  r.dpu.regs[intf + kIntfCountEn] = 0;
  begin();
  CHECK(submit().ok && r.hw.latchSleeps.empty());    // unsupported timing uses the old poll
  std::printf("PianoDpu latch timer, 64 flips: polls %u -> %u, worst wake lag %u -> %u us, IRQ waits %u -> %u\n",
              baseline[0], adaptive[0], baseline[1], adaptive[1], irqBaseline[0], irqAdaptive[0]);
}

static void testRgbScaler()
{
  Rig r;
  directCrossbar(r);
  CHECK(r.ready());
  const auto request = [](overlay::BaseSize size) {
    PianoDpuFlipRequest q{};
    q.size = sizeof q;
    q.version = kPianoDpuScaleVersion;
    q.width = size.width;
    q.height = size.height;
    q.rowBytes = overlay::scaledStride(size);
    return q;
  };
  auto up = request({2700, 1800});
  const auto originalWrites = r.dpu.writes.size();
  auto oldVersion = up;
  oldVersion.version = kPianoDpuFlipVersion;
  CHECK(r.f.requestScale(oldVersion, false) == kPianoDpuFlipVersionMismatch && r.dpu.writes.size() == originalWrites);
  CHECK(r.f.requestScale(up, true) == kPianoDpuFlipOff && r.dpu.writes.size() == originalWrites);
  r.f.cfg.scaler = true;
  auto invalid = request({12800, 8544});
  CHECK(r.f.requestScale(invalid, true) == kPianoDpuFlipPlan && r.dpu.writes.size() == originalWrites);

  // The complete identity programming trace is identical with the switch off or on.
  FakeSurface desktop(0x8d0000000ull, uint64_t(kPanelHeight) * kSplashStride);
  const auto nativeTrace = [&] {
    r.dpu.writes.clear();
    auto q = req(&desktop);
    CHECK(r.f.request(q) == kPianoDpuFlipShown);
    q = req(nullptr);
    CHECK(r.f.request(q) == kPianoDpuFlipShown);
    return r.dpu.writes;
  };
  // Warm the surface window, then measure register writes independent of its mapping.
  nativeTrace();
  r.f.cfg.scaler = false;
  const auto old = nativeTrace();
  r.f.cfg.scaler = true;
  CHECK(!old.empty() && old == nativeTrace());
  for (const auto &[address, value] : old) {
    (void)value;
    for (unsigned side = 0; side < 2; ++side)
      for (uint32_t reg : scaler::kRegisters)
        CHECK(address != kMdp + kPipes[side].base + reg);
  }

  // Save non-default firmware words to prove the return restores the actual state.
  r.dpu.regs[kMdp + kPipes[0].base + scaler::kPreload] = 0x104;
  r.dpu.regs[kMdp + kPipes[1].base + scaler::kMode] = 0x4000;
  const auto inherited0 = scaler::read(r.hw, 0), inherited1 = scaler::read(r.hw, 1);
  const auto checkMode = [&](overlay::BaseSize size, uint32_t leftW, uint32_t rightW, uint32_t x0, uint32_t x1, uint32_t y) {
    auto q = request(size);
    const auto writes = r.dpu.writes.size();
    const auto flushes = r.dpu.flushWrites;
    CHECK(r.f.requestScale(q, true) == kPianoDpuFlipShown && r.dpu.writes.size() == writes);
    CHECK(r.f.requestScale(q, false) == kPianoDpuFlipShown && r.dpu.flushWrites == flushes + 1);
    const auto flush = std::find(r.dpu.writes.begin() + writes, r.dpu.writes.end(),
                                 std::pair<uint64_t, uint32_t>{DpuModel::kFlush, 0x200c3});
    CHECK(flush != r.dpu.writes.end());
    for (unsigned side = 0; side < 2; ++side) {
      const uint64_t base = kMdp + kPipes[side].base;
      for (const uint32_t offset : scaler::kRegisters)
        CHECK(std::find_if(r.dpu.writes.begin() + writes, flush, [&](auto word) { return word.first == base + offset; }) != flush);
    }
    CHECK(r.f.current.scale == size && r.f.current.stride == q.rowBytes && !r.f.current.surface && r.f.watching());
    CHECK(r.dpu.act(0, kSrcSize) == (size.height << 16 | leftW));
    CHECK(r.dpu.act(1, kSrcSize) == (size.height << 16 | rightW));
    CHECK(r.dpu.act(0, kSrcXy) == 0 && r.dpu.act(1, kSrcXy) == leftW);
    CHECK(r.dpu.act(0, kOutSize) == 0x08580640 && r.dpu.act(1, kOutSize) == 0x08580640);
    CHECK(r.dpu.act(0, kOutXy) == 0 && r.dpu.act(1, kOutXy) == 1600);
    CHECK(r.dpu.act(0, scaler::kStepX) == x0 && r.dpu.act(1, scaler::kStepX) == x1);
    for (unsigned side = 0; side < 2; ++side) {
      CHECK(r.dpu.act(side, scaler::kStepY) == y && r.dpu.act(side, scaler::kMode) == 0x80034001);
      CHECK(r.dpu.act(side, scaler::kPreload) == 0x02040204 && r.dpu.act(side, kYStride0) == q.rowBytes);
    }
    CHECK(r.dpu.lastFetch.size() == 4 && r.dpu.lastFetch[2] == kSplash + leftW * 4 &&
          r.dpu.lastFetch.back() == kSplash + (size.height - 1) * q.rowBytes + size.width * 4 - 1);
    const auto latched = r.dpu.writes.size();
    CHECK(r.f.requestScale(q, false) == kPianoDpuFlipShown && r.dpu.writes.size() == latched);
  };
  checkMode({2700, 1800}, 1350, 1350, 0x1b0000, 0x1b0000, 0x1af75e);
  checkMode({3600, 2400}, 1800, 1800, 0x240000, 0x240000, 0x23f47e);
  checkMode({2701, 1801}, 1350, 1351, 0x1b0000, 0x1b051e, 0x1afb34);
  const auto beforeInvalid = r.dpu.writes.size();
  CHECK(r.f.requestScale(invalid, false) == kPianoDpuFlipPlan && r.dpu.writes.size() == beforeInvalid);
  auto boot = req(nullptr);
  CHECK(r.f.request(boot) == kPianoDpuFlipShown && sameTarget(r.f.current, Target{}));
  CHECK(scaler::read(r.hw, 0) == inherited0 && scaler::read(r.hw, 1) == inherited1);
  CHECK(r.dpu.act(1, kSrcXy) == 1600 && r.dpu.act(1, scaler::kMode) == 0x4000);
  CHECK(old == nativeTrace());

  r.dpu.underrunNext = true;
  CHECK(r.f.requestScale(up, false) == kPianoDpuFlipLatch && r.f.state == State::failed);
  CHECK(sameTarget(r.f.current, Target{}) && scaler::read(r.hw, 0) == inherited0 && scaler::read(r.hw, 1) == inherited1);

  Rig dma(2);
  CHECK(dma.ready());
  dma.f.cfg.scaler = true;
  const auto beforeDma = dma.dpu.writes.size();
  CHECK(dma.f.requestScale(up, false) == kPianoDpuFlipPlan && dma.dpu.writes.size() == beforeDma);

  Rig stuck;
  directCrossbar(stuck);
  CHECK(stuck.ready());
  stuck.f.cfg.scaler = true;
  CHECK(stuck.f.requestScale(up, true) == kPianoDpuFlipShown);
  stuck.dpu.latchNever = true;
  CHECK(stuck.f.requestScale(up, false) == kPianoDpuFlipIndeterminate && stuck.f.quarantined());
  CHECK(!stuck.f.current.scale.scaled() && stuck.dpu.act(0, scaler::kMode) == 0);

  // CTL accepts at the next edge. Bonded scanout needs the edge after that.
  for (bool underrun : {false, true}) {
    Rig late;
    directCrossbar(late);
    CHECK(late.ready());
    late.f.cfg.scaler = true;
    late.f.cfg.latchMs = 10;
    late.f.measuredFramePeriodUs = 8500;
    CHECK(late.f.framePeriodUs == 0 && late.f.latchLimitUs() == 10000);
    CHECK(late.f.scalerLatchLimitUs() == 19000);
    late.hw.advance(late.hw.nextFrame - late.hw.now - 5000);
    late.dpu.underrunNext = underrun;
    auto down = request({3600, 2400});
    const auto flushes = late.dpu.flushWrites;
    CHECK(late.f.requestScale(down, false) == (underrun ? kPianoDpuFlipLatch : kPianoDpuFlipShown));
    CHECK(down.latchUs > 10000 && !late.f.quarantined());
    CHECK(late.dpu.flushWrites == flushes + (underrun ? 2u : 1u));
    CHECK(late.dpu.act(0, kYStride0) == (underrun ? kSplashStride : down.rowBytes));
  }

  Rig idle;
  directCrossbar(idle);
  CHECK(idle.ready());
  idle.f.cfg.scaler = true;
  const uint64_t source0 = kMdp + kLmBase + lmStage(5) + kLmFgSrcSel;
  const uint64_t source1 = source0 + kLmStride;
  const uint64_t border0 = kMdp + kLmBase + kLmBorder0;
  idle.dpu.regs[border0] = 0x123;
  auto packed = request({3600, 2400});
  CHECK(idle.f.requestScale(packed, false) == kPianoDpuFlipShown && idle.dpu.act(0, kYStride0) == 14464);
  CHECK(idle.dpu.active[source0] == 0x4140 && idle.dpu.active[source1] == 0x4140);
  idle.hw.advance(1000000);  // no swaps or refreshes
  idle.dpu.status |= 1u << 26;
  idle.f.watch();
  CHECK(idle.dpu.act(0, kYStride0) == 12800);
  CHECK(idle.dpu.active[source0] == overlay::kNoSource && idle.dpu.active[source1] == overlay::kNoSource);
  CHECK(idle.dpu.active[border0] == 0);
  CHECK(idle.f.needsNativeCopy() && !idle.f.quarantined());
  auto recover = req(nullptr);
  CHECK(idle.f.request(recover) == kPianoDpuFlipPaused);
  idle.hw.advance(1000000);
  CHECK(idle.dpu.active[source0] == overlay::kNoSource && idle.dpu.active[source1] == overlay::kNoSource);
  CHECK(idle.f.finishNativeCopy() && !idle.f.needsNativeCopy());
  CHECK(idle.dpu.active[source0] == 0x4140 && idle.dpu.active[source1] == 0x4140 && idle.dpu.active[border0] == 0x123);
  CHECK(idle.dpu.act(0, kYStride0) == kSplashStride && idle.f.request(recover) == kPianoDpuFlipShown);

  Rig badNative;
  directCrossbar(badNative);
  CHECK(badNative.ready());
  badNative.f.cfg.scaler = true;
  CHECK(badNative.f.requestScale(packed, false) == kPianoDpuFlipShown);
  badNative.dpu.status |= 1u << 26;
  badNative.f.watch();
  CHECK(badNative.f.needsNativeCopy());
  badNative.dpu.regs[kMdp + kPipes[1].base + kYStride0] = uint32_t(packed.rowBytes);
  CHECK(!badNative.f.finishNativeCopy() && badNative.f.quarantined());
  CHECK(badNative.dpu.active[source0] == overlay::kNoSource && badNative.dpu.active[source1] == overlay::kNoSource);
  std::puts("PianoDpu scaler P1: two short-deadline and two idle watchdog cases passed");
  std::puts("PianoDpu RGB scaler: native trace, three scaled geometries, restoration, underrun, DMA refusal and latch quarantine");
}

static PianoDpuDirectRequest directRequest(Rig &r, FakeSurface *target)
{
  PianoDpuDirectRequest q{};
  q.flip = req(target);
  q.flip.size = sizeof q;
  q.flip.version = kPianoDpuDirectVersion;
  q.activeSlots = q.changedSlots = 1;
  q.producer = r.hw.producer;
  q.lease = target ? &target->lease : nullptr;
  q.seed = target ? target->seed : 0;
  return q;
}

static void testDirectScanout()
{
  const uint64_t bytes = kSplashStride * kPanelHeight;
  Rig r;
  CHECK(r.ready());
  directCrossbar(r);
  FakeSurface a(0x8c3000000ull, bytes), b(0x8d3000000ull, bytes), bad(0x8e3000000ull, bytes);
  const auto direct = [&](FakeSurface *target) { return directRequest(r, target); };
  auto qa = direct(&a), qb = direct(&b), shadow = direct(nullptr);
  const auto bootWrites = r.dpu.writes.size();
  const auto bootMaps = r.smmu.writes.size();
  CHECK(r.f.requestDirect(qa) == kPianoDpuFlipOff);
  CHECK(!r.f.directBusy() && !a.refs && r.dpu.writes.size() == bootWrites && r.smmu.writes.size() == bootMaps);

  r.f.cfg.directScanout = true;
  const auto reject = [&](PianoDpuDirectRequest invalid, uint32_t reason) {
    const auto dpuWrites = r.dpu.writes.size();
    CHECK(r.f.requestDirect(invalid) == reason && r.dpu.writes.size() == dpuWrites && !bad.refs);
  };
  auto invalid = direct(&bad);
  invalid.flip.version = kPianoDpuFlipVersion;
  reject(invalid, kPianoDpuFlipVersionMismatch);
  invalid = direct(&bad);
  invalid.activeSlots = 6;
  invalid.changedSlots = 7;
  reject(invalid, kPianoDpuFlipPlan);  // flash2242 clears slot 0 and brings in slots 1 and 2
  invalid = direct(&bad);
  invalid.activeSlots = 3;
  reject(invalid, kPianoDpuFlipPlan);
  invalid = direct(&bad);
  invalid.lease = nullptr;
  reject(invalid, kPianoDpuFlipFence);
  invalid = direct(&bad);
  invalid.flip.width += 1;
  reject(invalid, kPianoDpuFlipSize);
  invalid = direct(&bad);
  invalid.flip.rowBytes += 4;
  reject(invalid, kPianoDpuFlipStride);
  invalid = direct(&bad);
  invalid.flip.format = 0x34323076u;
  reject(invalid, kPianoDpuFlipFormat);
  invalid = direct(&bad);
  invalid.seed += 1;
  reject(invalid, kPianoDpuFlipStale);
  auto &rightStage = r.dpu.regs[kMdp + kLmBase + kLmStride + lmStage(5) + kLmFgSrcSel];
  rightStage = 0x4041;
  reject(direct(&bad), kPianoDpuFlipPlan);
  rightStage = 0x4140;
  bad.mapFails = true;
  reject(direct(&bad), kPianoDpuFlipMemory);
  bad.mapFails = false;
  r.hw.failCleanBytes = bytes;
  reject(direct(&bad), kPianoDpuFlipClean);
  r.hw.failCleanBytes = 0;
  CHECK(!r.f.directBusy() && flip::sameTarget(r.f.current, Target{}));

  // Drive the same NativeGopDisplay admission predicate, then the actual
  // DPU request and its pinned SMMU windows. The model surfaces are scattered.
  gopdirect::Layer layer;
  layer.src = layer.dst = {0, 0, kPanelWidth, kPanelHeight};
  layer.identityTransform = true;
  layer.color = gopdirect::Color::matchingSdr;
  layer.surface = {{1, a.seed}, kFourccBgra, 0, 4, kPanelWidth, kPanelHeight, 0, kSplashStride, bytes,
                   gopdirect::Layout::linear, gopdirect::Fence::retired, {}};
  FakeSurface *shown = nullptr;
  for (unsigned n = 0; n < 12; ++n) {
    auto &next = n % 2 ? b : a;
    auto q = direct(&next);
    CHECK(gopdirect::compositorHandoff(true, q.activeSlots, q.changedSlots, layer) == gopdirect::Reason::none);
    r.hw.beforeFrame = [&] { CHECK(next.refs == 1 && (!shown || shown->refs == 1)); };
    CHECK(r.f.requestDirect(q) == kPianoDpuFlipShown);
    r.hw.beforeFrame = {};
    CHECK(r.f.directBusy() && next.refs == 1 && (!shown || !shown->refs));
    CHECK(r.hw.liveCookies == 1 && !r.dpu.lastFetch.empty() && r.dpu.lastFetch.front() == next.pages.front());
    shown = &next;
  }

  const auto beforeSameBacking = r.dpu.writes.size();
  CHECK(r.f.requestDirect(qb) == kPianoDpuFlipStale && r.dpu.writes.size() == beforeSameBacking && b.refs == 1);
  invalid = direct(&bad);
  invalid.producer.reset -= 2;
  reject(invalid, kPianoDpuFlipFence);

  const auto stillShown = r.dpu.lastFetch;
  invalid = direct(&bad);
  invalid.activeSlots = 6;
  invalid.changedSlots = 7;
  reject(invalid, kPianoDpuFlipPlan);
  CHECK(r.dpu.lastFetch == stillShown && b.refs == 1);
  rightStage = 0x4041;
  const auto beforeInvalidShadow = r.dpu.writes.size();
  CHECK(r.f.requestDirect(shadow) == kPianoDpuFlipIndeterminate && r.dpu.writes.size() == beforeInvalidShadow && b.refs == 1);
  rightStage = 0x4140;
  for (unsigned transition = 0; transition < 3; ++transition) {  // blank, sleep, runtime mode
    CHECK(r.f.directBusy());  // timing and power check this guard while holding the flip lock
    r.hw.beforeFrame = [&] { CHECK(b.refs == 1); };
    CHECK(r.f.requestDirect(shadow) == kPianoDpuFlipShown);
    r.hw.beforeFrame = {};
    CHECK(!r.f.directBusy() && !b.refs && !r.hw.liveCookies && r.dpu.lastFetch.front() == kSplash);
    CHECK(r.f.requestDirect(qb) == kPianoDpuFlipShown);
  }

  r.dpu.latchNever = true;
  CHECK(r.f.requestDirect(qa) == kPianoDpuFlipIndeterminate);
  CHECK(a.refs == 1 && b.refs == 1 && a.lease.references == 1 && b.lease.references == 1 && r.f.directBusy());
  const auto timeoutWrites = r.dpu.writes.size();
  CHECK(r.f.requestDirect(qb) == kPianoDpuFlipIndeterminate && r.dpu.writes.size() == timeoutWrites);
  CHECK(r.f.requestDirect(shadow) == kPianoDpuFlipIndeterminate && a.refs == 1 && b.refs == 1);
  r.dpu.latchNever = false;
  CHECK(r.f.requestDirect(shadow) == kPianoDpuFlipShown && !r.f.directBusy());
  CHECK(!a.refs && !b.refs && !r.hw.liveCookies && r.dpu.lastFetch.front() == kSplash);
}

static void testDirectLeaseHandoff()
{
  Rig r;
  CHECK(r.ready());
  directCrossbar(r);
  r.f.cfg.directScanout = true;
  constexpr uint64_t bytes = kSplashStride * kPanelHeight;
  FakeSurface ordinary(0x8c3000000ull, bytes), a(0x8d3000000ull, bytes), b(0x8e3000000ull, bytes);
  auto frame = req(&ordinary);
  auto first = directRequest(r, &a), next = directRequest(r, &b), shadow = directRequest(r, nullptr);
  CHECK(r.f.request(frame) == kPianoDpuFlipShown && ordinary.refs == 1);
  CHECK(r.f.requestDirect(first) == kPianoDpuFlipShown && a.lease.references == 1 && !ordinary.refs);
  r.hw.beforeFrame = [&] {
    CHECK(a.lease.references == 1 && b.lease.references == 1);
    b.lease.effective = false;
  };
  CHECK(r.f.requestDirect(next) == kPianoDpuFlipIndeterminate);
  CHECK(a.lease.references == 1 && b.lease.references == 1 && !a.lease.drops && !b.lease.drops);
  r.hw.beforeFrame = {};
  CHECK(r.f.requestDirect(shadow) == kPianoDpuFlipShown);
  CHECK(!a.lease.references && !b.lease.references && a.lease.drops == 1 && b.lease.drops == 1);
  CHECK(r.f.requestDirect(shadow) == kPianoDpuFlipShown && a.lease.drops == 1 && b.lease.drops == 1);
}

static void testDirectTimeoutAndReset()
{
  const uint64_t bytes = kSplashStride * kPanelHeight;
  enum Failure { mapTlb, retirementTlb, rightLink, reset, restart };
  for (auto failure : {mapTlb, retirementTlb, rightLink, reset, restart}) {
    Rig r;
    CHECK(r.ready());
    directCrossbar(r);
    r.f.cfg.directScanout = true;
    FakeSurface a(0x8c3000000ull, bytes), b(0x8d3000000ull, bytes);
    auto qa = directRequest(r, &a), qb = directRequest(r, &b), shadow = directRequest(r, nullptr);
    CHECK(r.f.requestDirect(qa) == kPianoDpuFlipShown);
    const int shown = r.f.slots.shown;
    if (failure == mapTlb) r.smmu.syncStuck = true;                 // map and map-error cleanup
    if (failure == retirementTlb) r.hw.beforeFrame = [&] { r.smmu.syncStuck = true; };  // outgoing window invalidation
    if (failure == rightLink) r.dpu.rightStalled = true;               // CTL/left progress alone
    if (failure == reset) r.hw.beforeFrame = [&] { r.hw.producer.reset = 4; };  // reset during latch
    if (failure == restart) r.hw.beforeFrame = [&] { r.hw.producer.producer += 1ull << 32; };  // producer restart
    CHECK(r.f.requestDirect(qb) == kPianoDpuFlipIndeterminate);
    r.hw.beforeFrame = {};
    CHECK(a.refs == 1 && b.refs == 1 && a.lease.references == 1 && b.lease.references == 1 && r.f.directBusy());
    if (failure == mapTlb || failure == retirementTlb) {
      if (failure == retirementTlb)
        CHECK(shown >= 0 && r.f.slots.slot[shown].quarantined);
      else
        CHECK(r.f.slots.find(qb.flip.surface, qb.flip.memory) == -1);
      const int victim = r.f.slots.victim();
      CHECK(victim < 0 || !r.f.slots.slot[victim].quarantined);
      CHECK(r.f.requestDirect(shadow) == kPianoDpuFlipIndeterminate);
      CHECK(r.f.directBusy() && r.f.directShadowLatched);
      CHECK(r.dpu.lastFetch.front() == kSplash);
      // Retry just the invalidation. The already accepted shadow stays on both links.
      const unsigned flushes = r.dpu.flushWrites;
      r.smmu.syncStuck = false;
      CHECK(r.f.requestDirect(shadow) == kPianoDpuFlipShown && r.dpu.flushWrites == flushes);
    } else {
      if (failure == rightLink) {
        CHECK(r.f.requestDirect(shadow) == kPianoDpuFlipIndeterminate && a.refs == 1 && b.refs == 1);
        r.dpu.rightStalled = false;
      }
      CHECK(r.f.requestDirect(shadow) == kPianoDpuFlipShown);
    }
    CHECK(!r.f.directBusy() && !a.refs && !b.refs && !a.lease.references && !b.lease.references && !r.hw.liveCookies);
    CHECK(r.dpu.lastFetch.front() == kSplash);
  }
}

static void testModeQuarantineHoldsScanout()
{
  for (bool direct : {false, true}) {
    Rig r;
    CHECK(r.ready());
    r.f.cfg.watchS = 1;
    const uint64_t bytes = kSplashStride * kPanelHeight;
    FakeSurface a(0x8c3000000ull, bytes), b(0x8d3000000ull, bytes);
    auto next = req(&b), boot = req(nullptr);
    auto shadow = directRequest(r, nullptr);
    if (direct) {
      directCrossbar(r);
      r.f.cfg.directScanout = true;
      auto first = directRequest(r, &a), second = directRequest(r, &b);
      CHECK(r.f.requestDirect(first) == kPianoDpuFlipShown);
      r.dpu.latchNever = true;
      CHECK(r.f.requestDirect(second) == kPianoDpuFlipIndeterminate);
      CHECK(b.refs == 1 && b.lease.references == 1);
    } else {
      auto first = req(&a);
      CHECK(r.f.request(first) == kPianoDpuFlipShown);
    }
    CHECK(r.f.watching() && a.refs == 1);
    const int shown = r.f.slots.shown, pending = r.f.slots.pending;
    const auto before = r.f.current;
    const auto dpuWrites = r.dpu.writes.size(), smmuWrites = r.smmu.writes.size();
    r.f.quarantine();
    r.dpu.latchNever = false;
    CHECK(!r.f.watching());
    r.f.watch();
    CHECK(r.f.request(next) == kPianoDpuFlipIndeterminate);
    CHECK(r.f.request(boot) == kPianoDpuFlipIndeterminate);
    CHECK(r.f.requestDirect(shadow) == kPianoDpuFlipIndeterminate);
    CHECK(!r.f.ladder(r.s, r.m, false));
    CHECK(r.f.slots.shown == shown && r.f.slots.pending == pending && flip::sameTarget(before, r.f.current));
    CHECK(r.dpu.writes.size() == dpuWrites && r.smmu.writes.size() == smmuWrites);
    CHECK(a.refs == 1 && (direct ? a.lease.references == 1 && b.refs == 1 && b.lease.references == 1 : !b.refs));
    // End the model's lifetime without performing a hardware retirement.
    for (auto &slot : r.f.slots.slot)
      if (slot.cookie) r.hw.surfaceRelease(slot.cookie);
    CHECK(!r.hw.liveCookies && !a.refs && !b.refs);
  }
}

static void testSharedBankPrimaryRecovery()
{
  Rig r;
  CHECK(r.ready());
  r.f.sharedContext = r.hw.sharedSmmu = true;
  const auto cb = r.smmu.cb();
  // AS=0 ignores the upper byte of TTBR0.ASID. It must not be written to TLBIVAL.
  r.f.found.ttbr0hi |= 0xa5000000u;
  const uint64_t dpPage = dp::slotIova(0) >> 12;
  r.smmu.tlb[dpPage] = 0x8c1000;
  r.smmu.writes.clear();
  FakeSurface surface(0x8c3000000ull, kSplashStride * kPanelHeight);
  auto flip = req(&surface);
  CHECK(r.f.request(flip) == kPianoDpuFlipShown);
  const auto count = unsigned(surface.pages.size()) + sm::kGuardPages;
  CHECK(r.hw.leafInvalidations == count);
  const auto panel = r.ram.cpu;
  r.smmu.fault(dp::slotIova(0) - 4096, 3, 1u << 1);
  r.f.watch();
  CHECK(r.f.state == State::ready && surface.refs == 1 && r.ram.cpu == panel);
  CHECK(r.smmu.rd(cb + sm::kFsr) == 1u << 1); // raw fault stays visible to PianoDp
  r.smmu.fault(sm::slotIova(0), 3, 1u << 1); // MULTI means attribution is ambiguous
  r.f.watch();
  CHECK(r.f.state == State::failed && r.f.smmuOn && !surface.refs && r.hw.leafInvalidations == 2 * count);
  CHECK(r.smmu.tlb.at(dpPage) == 0x8c1000);
  for (const auto &[offset, value] : r.smmu.writes)
    CHECK(offset == cb + sm::kTlbSync && value == UINT32_MAX);
}

static uint64_t cursorStagePa(unsigned side)
{
  return kMdp + kLmBase + side * kLmStride + lmStage(overlay::kCursorStage);
}

static bool readyCursor(Rig &r)
{
  r.dpu.regs[kMdp + kPipes[1].base + kOutXy] = 1600;
  for (unsigned side = 0; side < 2; ++side) {
    const uint64_t lm = kMdp + kLmBase + side * kLmStride;
    const uint64_t base = lm + lmStage(5);
    r.dpu.regs[lm + kLmBgSrcSel] = overlay::kNoSource;
    r.dpu.regs[lm + lmStage(0) + kLmFgSrcSel] = overlay::kNoSource;
    r.dpu.regs[base + kLmFgSrcSel] = 0x4140;
    r.dpu.regs[base + kLmBlendOp] = 0x400;
    r.dpu.regs[base + kLmConstAlpha] = 0xffff0000;
    r.dpu.active[cursorStagePa(side) + kLmFgSrcSel] = overlay::kNoSource;
  }
  survey(r.s, [&](uint64_t addr) { return r.dpu.rd(addr); });
  return r.ready() && r.f.cursorRoute();
}

static PianoDpuCursorRequest cursorReq(FakeSurface *glyph, int32_t x = 100, int32_t y = 100)
{
  PianoDpuCursorRequest r{};
  r.glyph = req(glyph, 512);
  r.glyph.width = r.glyph.height = 128;
  r.glyphSeed = glyph ? glyph->seed : 0;
  r.glyphW = r.glyphH = 128;
  r.x = x;
  r.y = y;
  return r;
}

static void checkCursorStage(Rig &r, bool shown)
{
  for (unsigned side = 0; side < 2; ++side)
    CHECK(r.dpu.active[cursorStagePa(side) + kLmFgSrcSel] == (shown ? 0xc004u : 0xc0c0u));
  const auto ctl = kMdp + kCtlBase;
  CHECK((r.dpu.active[ctl + kCtlFetchActive] & overlay::kCursorFetch) == (shown ? overlay::kCursorFetch : 0));
  CHECK((r.dpu.active[ctl + kCtlPipeActive] & overlay::kCursorFetch) == (shown ? overlay::kCursorFetch : 0));
}

static void testCursorGeometry()
{
  using R = PianoDpuCursorResult;
  Rig r;
  CHECK(readyCursor(r));
  r.f.sharedContext = r.hw.sharedSmmu = true;
  FakeSurface glyph(kXnuDramBase + 0x6000000, 65536), alt(kXnuDramBase + 0x7000000, 65536);
  struct Case {
    int32_t x, y;
    overlay::Rect src, dst;
  };
  const Case placements[] = {
    {100, 100, {0, 0, 128, 128}, {100, 100, 128, 128}},
    {1701, 101, {0, 0, 128, 128}, {1701, 101, 128, 128}},
    {1577, 100, {0, 0, 128, 128}, {1577, 100, 128, 128}},
    {-23, 100, {23, 0, 105, 128}, {0, 100, 105, 128}},
    {3191, 100, {0, 0, 9, 128}, {3191, 100, 9, 128}},
    {100, -9, {0, 9, 128, 119}, {100, 0, 128, 119}},
    {100, 2129, {0, 0, 128, 7}, {100, 2129, 128, 7}},
  };
  const auto pack = [](int32_t high, int32_t low) { return (uint32_t(high) << 16) | uint32_t(low); };
  for (unsigned i = 0; i < sizeof placements / sizeof *placements; ++i) {
    const auto &p = placements[i];
    auto move = cursorReq(&glyph, p.x, p.y);
    r.dpu.writes.clear();
    CHECK(r.f.requestCursor(move) == R::shown && move.flushed && move.moved == (i != 0) && move.newSurface == (i == 0));
    checkCursorStage(r, true);
    CHECK(r.dpu.act(8, kSrcSize) == pack(p.src.h, p.src.w) && r.dpu.act(8, kSrcXy) == pack(p.src.y, p.src.x));
    CHECK(r.dpu.act(8, kOutSize) == pack(p.dst.h, p.dst.w) && r.dpu.act(8, kOutXy) == pack(p.dst.y, p.dst.x));
    CHECK(r.dpu.lastFetch.size() == 6 && r.dpu.lastFetch[4] == glyph.pages[p.src.y / 8] + (p.src.y % 8) * 512 + p.src.x * 4);
    CHECK(std::count(r.dpu.writes.begin(), r.dpu.writes.end(),
                     std::pair<uint64_t, uint32_t>{DpuModel::kFlush, i ? 0x2000 : 0x220c0}) == 1);
    if (!i) {
      const auto writeAt = [&](uint64_t reg) {
        return std::find_if(r.dpu.writes.begin(), r.dpu.writes.end(), [&](auto w) { return w.first == reg; });
      };
      const auto ctlWrite = writeAt(kMdp + kCtlBase + kCtlFetchActive);
      for (unsigned side = 0; side < 2; ++side) {
        const auto stage = cursorStagePa(side);
        CHECK(writeAt(overlay::kCursorSspp + kSrcFormat) < writeAt(stage + kLmConstAlpha));
        CHECK(writeAt(stage + kLmConstAlpha) < writeAt(stage + kLmBlendOp) && writeAt(stage + kLmBlendOp) < ctlWrite);
        CHECK(ctlWrite < writeAt(stage + kLmFgSrcSel) && writeAt(stage + kLmFgSrcSel) < writeAt(DpuModel::kFlush));
      }
    }
    for (const auto &write : r.dpu.writes) {
      CHECK(write.first < kMdp + kPipes[0].base || write.first >= kMdp + kPipes[1].base + 0x344);
      if (i) CHECK(write.first < kMdp + kLmBase || write.first >= kMdp + kLmBase + 2 * kLmStride);
      if (i == 1 || i == 2)
        CHECK(write.first == overlay::kCursorSspp + kOutXy || write.first == DpuModel::kFlush ||
              write.first == kMdp + kTopIntrEn || write.first == kMdp + kTopIntrClear);
    }
  }
  for (unsigned side = 0; side < 2; ++side) {
    CHECK(r.dpu.rd(cursorStagePa(side) + kLmBlendOp) == 0x40000600);
    CHECK(r.dpu.rd(cursorStagePa(side) + kLmConstAlpha) == 0x03ff0000);
  }
  CHECK(r.dpu.act(8, kSrcFormat) == 0x237ff && r.dpu.rd(overlay::kCursorSspp + kUnpack) == 0x03020001);
  const uint32_t firstIova = r.dpu.act(8, kSrc0Addr);
  auto different = cursorReq(&alt, 100, 2129);
  r.hw.traceClean = true;
  r.hw.cleanEvents.clear();
  CHECK(r.f.requestCursor(different) == R::shown && different.flushed && !different.moved && different.newSurface);
  CHECK(r.dpu.act(8, kSrc0Addr) != firstIova && glyph.refs == 1 && alt.refs == 1);
  auto clean = std::find(r.hw.cleanEvents.begin(), r.hw.cleanEvents.end(), "clean");
  auto flush = std::find(r.hw.cleanEvents.begin(), r.hw.cleanEvents.end(), "flush");
  CHECK(clean != r.hw.cleanEvents.end() && flush != r.hw.cleanEvents.end() && clean < flush);
  r.hw.cleanEvents.clear();
  different.glyphSeed = ++alt.seed; // same address, rewritten glyph
  CHECK(r.f.requestCursor(different) == R::shown && different.flushed && !different.moved && different.newSeed && !different.newSurface);
  CHECK(std::find(r.hw.cleanEvents.begin(), r.hw.cleanEvents.end(), "clean") != r.hw.cleanEvents.end());
  auto outside = cursorReq(&glyph, INT32_MIN, INT32_MAX);
  CHECK(r.f.requestCursor(outside) == R::shown && outside.flushed);
  checkCursorStage(r, false);
  auto hide = cursorReq(nullptr);
  CHECK(r.f.requestCursor(hide) == R::shown && !hide.flushed);
  CHECK(r.dpu.lastFetch.size() == 4);
  r.f.revert("model done");
  CHECK(!glyph.refs && !alt.refs && !r.hw.liveCookies);
  CHECK(r.hw.leafInvalidations == 4 * (16 + sm::kGuardPages));
  std::puts("PianoDpu DMA4: 7 placements, seam, off-panel and hidden, new surface and seed change");
}

static void testCursorFrameOrder()
{
  using R = PianoDpuCursorResult;
  Rig r;
  CHECK(readyCursor(r));
  FakeSurface a(kXnuDramBase + 0x2000000, kPanelHeight * kSplashStride);
  FakeSurface b(kXnuDramBase + 0x4000000, kPanelHeight * kSplashStride);
  FakeSurface glyph(kXnuDramBase + 0x6000000, 65536);
  auto show = cursorReq(&glyph, 1560);
  auto hide = cursorReq(nullptr);
  show.frame = req(&a);
  hide.frame = req(&b);
  show.flipFrame = hide.flipFrame = true;
  for (auto *swap : {&show, &hide}) {
    const bool visible = swap == &show;
    const auto previous = r.dpu.act(0, kSrc0Addr);
    unsigned withFlush = 0;
    r.hw.beforeFrame = [&] {
      if (!r.dpu.pendingFlush) return;
      ++withFlush;
      CHECK(r.dpu.pendingFlush == 0x220c3 && r.dpu.act(0, kSrc0Addr) == previous);
      CHECK(r.dpu.rd(kMdp + kPipes[0].base + kSrc0Addr) != previous);
      checkCursorStage(r, !visible);
    };
    const unsigned flushes = r.dpu.flushWrites;
    CHECK(r.f.requestCursor(*swap) == R::shown && withFlush == 1 && r.dpu.flushWrites == flushes + 1);
    checkCursorStage(r, visible);
    CHECK(r.dpu.act(0, kSrc0Addr) != previous && r.dpu.lastFetch.front() == (visible ? a : b).pages.front());
  }
  r.hw.beforeFrame = {};
  r.f.revert("model done");
  CHECK(!a.refs && !b.refs && !glyph.refs && !r.hw.liveCookies);
  std::puts("PianoDpu DMA4: show and hide share the frame flip's CTL latch");
}

static void testCursorRefusals()
{
  using R = PianoDpuCursorResult;
  const R reasons[] = {R::off, R::format, R::size, R::mapping, R::clean, R::route, R::readback, R::direct, R::scaled,
                       R::paused, R::frame, R::latch, R::fault, R::underrun};
  for (auto reason : reasons) {
    Rig r;
    CHECK(readyCursor(r));
    FakeSurface glyph(kXnuDramBase + 0x6000000, 65536), alt(kXnuDramBase + 0x7000000, 65536);
    auto show = cursorReq(&glyph), next = cursorReq(&alt, 1701);
    CHECK(r.f.requestCursor(show) == R::shown);
    const auto flushes = r.dpu.flushWrites;
    switch (reason) {
      case R::off: r.f.state = State::off; break;
      case R::format: next.glyph.format = 1; break;
      case R::size: next.glyph.width = 129; break;
      case R::mapping: alt.mapFails = true; break;
      case R::clean: r.hw.failCleanBytes = alt.length; break;
      case R::route: r.dpu.regs[kMdp + kCtlBase + kCtlStride + kCtlFetchActive] = overlay::kCursorFetch; break;
      case R::readback: r.dpu.ignoredWrite = overlay::kCursorSspp + kOutXy; break;
      case R::direct: r.f.directShown = true; break;
      case R::scaled: r.f.current.scale = {1600, 1068}; break;
      case R::paused: CHECK(r.f.cursorDisplay(false)); break;
      case R::frame:
        next.flipFrame = true;
        next.frame = req(&alt, 12800, 1);
        break;
      case R::latch:
        r.dpu.latchNever = true;
        r.hw.beforeFrame = [&] {
          if (r.dpu.flushWrites > flushes + 1) r.dpu.latchNever = false;
        };
        break;
      case R::fault: r.smmu.faultAfter = 5; break;
      case R::underrun: r.dpu.underrunNext = true; break;
      default: CHECK(false); break;
    }
    const auto got = r.f.requestCursor(next);
    if (got != reason) std::printf("cursor refusal %s returned %s\n", kPianoDpuCursorResults[unsigned(reason)], kPianoDpuCursorResults[unsigned(got)]);
    CHECK(got == reason && !next.flushed && !r.f.quarantined());
    checkCursorStage(r, false);
    CHECK(r.dpu.lastFetch.size() == 4);
    r.f.current.scale = {};
    r.hw.beforeFrame = {};
    if (r.f.smmuOn) r.f.revert("model done");
    CHECK(!glyph.refs && !alt.refs && !r.hw.liveCookies);
  }
  std::puts("PianoDpu DMA4: 14 refusals leave no cursor staged");
}

// A DP lease that routes the cursor plane's pipe is the plane's other owner: the cursor request is refused like one beside a direct
// scanout (the cursor is composed), and the plane comes back as soon as the lease no longer holds the pipe.
static void testCursorDpLease()
{
  using R = PianoDpuCursorResult;
  Rig r;
  CHECK(readyCursor(r));
  FakeSurface glyph(kXnuDramBase + 0x6000000, 65536), alt(kXnuDramBase + 0x7000000, 65536);
  auto show = cursorReq(&glyph), next = cursorReq(&alt, 1701);
  CHECK(r.f.requestCursor(show) == R::shown);
  static bool held = true;
  static unsigned asked = 0;
  held = true;
  asked = 0;
  r.f.cfg.dpHoldsPipe = [](unsigned pipe) {
    ++asked;
    return held && pipe == overlay::kCursorPipe;
  };
  CHECK(r.f.requestCursor(next) == R::direct && asked == 1 && !next.flushed);
  checkCursorStage(r, false);
  // Another pipe of a DP lease is not this plane's: the cursor is shown again.
  held = false;
  CHECK(r.f.requestCursor(next) == R::shown && asked == 2);
  held = true;
  CHECK(r.f.requestCursor(show) == R::direct && asked == 3);
  checkCursorStage(r, false);
  r.f.cfg.dpHoldsPipe = nullptr;
  CHECK(r.f.requestCursor(show) == R::shown);
  CHECK(r.f.clearCursor());
  if (r.f.smmuOn) r.f.revert("model done");
  CHECK(!glyph.refs && !alt.refs && !r.hw.liveCookies);
  std::puts("PianoDpu DMA4: a DP lease on the cursor pipe refuses the plane, any other pipe does not");
}

static void testCursorLifecycle()
{
  using Op = PianoDpuCursorOp;
  using R = PianoDpuCursorResult;
  Rig r;
  CHECK(readyCursor(r));
  CHECK(r.f.cursorProbe());
  CHECK(r.hw.said("step 5: DMA4 x=1472 latched fsr=00000000 underrun=00000000") &&
        r.hw.said("step 5: DMA4 x=1536 latched fsr=00000000 underrun=00000000") &&
        r.hw.said("step 5: DMA4 x=3136 latched fsr=00000000 underrun=00000000"));
  checkCursorStage(r, false);
  CHECK(!r.hw.testGlyph.refs && !r.hw.liveCookies);
  FakeSurface glyph(kXnuDramBase + 0x6000000, 65536);
  auto show = cursorReq(&glyph);
  // The panel and mode workers use clearCursor under the timing lock.
  for (unsigned transition = 0; transition < 2; ++transition) {
    CHECK(r.f.requestCursor(show) == R::shown);
    CHECK(r.f.clearCursor());
    checkCursorStage(r, false);
  }
  // Display-off holds the plane disabled through dark idle and late swaps.
  CHECK(r.f.requestCursor(show) == R::shown);
  PianoDpuCursorRequest power{};
  power.op = Op::displayOff;
  CHECK(r.f.requestCursor(power) == R::shown && r.f.requestCursor(show) == R::paused);
  checkCursorStage(r, false);
  power.op = Op::displayOn;
  CHECK(r.f.requestCursor(power) == R::shown && r.f.requestCursor(show) == R::shown);
  CHECK(r.f.watching());
  r.dpu.status |= kUnderrunBits;
  r.f.watch();
  checkCursorStage(r, false);
  CHECK(r.f.state == State::failed && !glyph.refs && !r.hw.liveCookies);
  std::puts("PianoDpu DMA4: panel and mode preparation, dark/late swap, wake and idle watchdog");
}

static void testCursorUnconfirmedRetirement()
{
  using R = PianoDpuCursorResult;
  Rig r;
  CHECK(readyCursor(r));
  FakeSurface glyph(kXnuDramBase + 0x6000000, 65536);
  auto show = cursorReq(&glyph);
  // One mixer rejects the initial selector. The other may have accepted it.
  r.dpu.ignoredWrite = cursorStagePa(1) + kLmFgSrcSel;
  CHECK(r.f.requestCursor(show) == R::readback);
  checkCursorStage(r, false);
  r.dpu.ignoredWrite = 0;
  CHECK(r.f.requestCursor(show) == R::shown);

  r.dpu.latchNever = true;
  CHECK(!r.f.clearCursor() && r.f.quarantined());
  CHECK(r.f.smmuOn && glyph.refs == 1);
  CHECK(r.dpu.rd(cursorStagePa(0) + kLmFgSrcSel) == overlay::kNoSource &&
        r.dpu.rd(cursorStagePa(1) + kLmFgSrcSel) == overlay::kNoSource);
  // End the host model without treating a shadow write as hardware retirement.
  r.hw.surfaceRelease(r.f.window(sm::kSlots).cookie);
  CHECK(!glyph.refs && !r.hw.liveCookies);
}

int main(int argc, char **argv)
{
  if (argc > 1) {   // dpu_flip_host N: step N against the model, its log lines as the kernel prints them (docs/drivers/dpu.md §8)
    Rig r;
    r.hw.verbose = true;
    r.hw.attachIrq();
    r.f.cfg.level = unsigned(argv[1][0] - '0');
    r.f.cfg.holdMs = 2000;
    r.f.cfg.minuteMs = 60000;
    r.f.ladder(r.s, r.m, false);
    if (r.f.cfg.level == 4) {
      FakeSurface a(0x8d0000000ull, 2136ull * 12800);
      PianoDpuFlipRequest q = req(&a);
      r.f.request(q);
      r.hw.advance(61000000);
      q = req(nullptr);
      r.f.request(q);
      q = req(&a, 12800, 0x52476841);
      r.f.request(q);
    }
    return 0;
  }
  testTables();
  testSlotClockWrap();
  testPlan();
  testEnable();
  testBankOn();
  testLadder();
  testService();
  testClean();
  testConditionalClean();
  testBackingChangesDuringClean();
  testVariants();
  testSafety();
  testIrq();
  testSharedPrepare();
  testCheckSurface();
  testCadence();
  testFlipRing();
  testLatchTimer();
  testRgbScaler();
  testDirectScanout();
  testDirectLeaseHandoff();
  testDirectTimeoutAndReset();
  testModeQuarantineHoldsScanout();
  testSharedBankPrimaryRecovery();
  testCursorGeometry();
  testCursorFrameOrder();
  testCursorRefusals();
  testCursorDpLease();
  testCursorLifecycle();
  testCursorUnconfirmedRetirement();
  if (failures) {
    std::printf("%d failures\n", failures);
    return 1;
  }
  std::printf("PianoDpu B1b host tests: all passed\n");
  return 0;
}
